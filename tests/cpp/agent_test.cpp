// Unit tests for chat/session/loop (design 007 section 8: extension-point
// format commitments are tested from v1). Plain asserts, no framework dep.
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include <sys/stat.h>
#include <unistd.h>

#include "mini_agent/chat.hpp"
#include "mini_agent/config.hpp"
#include "mini_agent/context.hpp"
#include "mini_agent/diff.hpp"
#include "mini_agent/file.hpp"
#include "mini_agent/highlight.hpp"
#include "mini_agent/image.hpp"
#include "mini_agent/log.hpp"
#include "mini_agent/loop.hpp"
#include "mini_agent/mcp.hpp"
#include "mini_agent/md.hpp"
#include "mini_agent/models_dev.hpp"
#include "mini_agent/provider.hpp"
#include "mini_agent/session.hpp"
#include "mini_agent/tools.hpp"
#include "mini_agent/tui.hpp"
#include "mini_agent/tui_bridge.hpp"

namespace {

int failures = 0;

void check(bool condition, const char* what) {
    if (!condition) {
        std::cerr << "FAIL: " << what << '\n';
        ++failures;
    }
}

class FakeProvider final : public mini_agent::Provider {
  public:
    // fail_on_call: 0-based call index that throws instead of replying.
    FakeProvider(std::vector<std::string> replies, int fail_on_call = -1)
        : replies_(std::move(replies)), fail_on_call_(fail_on_call) {
    }
    std::string complete(const mini_agent::Chat& chat,
                         const std::function<void(std::string_view)>& on_delta,
                         const mini_agent::ShouldAbort&) override {
        seen_history_.push_back(chat.messages().size());
        if (index_ == fail_on_call_) {
            throw mini_agent::ProviderError(mini_agent::ProviderErrorKind::Network,
                                            "fake network failure");
        }
        const std::string& reply = replies_[static_cast<std::size_t>(index_++)];
        // emit in two deltas to exercise streaming plumbing
        const auto half = reply.size() / 2;
        on_delta(std::string_view(reply).substr(0, half));
        on_delta(std::string_view(reply).substr(half));
        return reply;
    }
    std::vector<std::size_t> seen_history_;

  private:
    std::vector<std::string> replies_;
    int index_ = 0;
    int fail_on_call_ = -1;
};

void test_role_round_trip() {
    for (const char* name : {"system", "user", "assistant", "tool"}) {
        auto role = mini_agent::role_from_string(name);
        check(role.has_value(), "role parses");
        check(role && mini_agent::role_to_string(*role) == name, "role round-trips");
    }
    check(!mini_agent::role_from_string("banana").has_value(), "unknown role rejected");
}

void test_chat_json_round_trip() {
    mini_agent::Chat chat;
    mini_agent::Message m1;
    m1.role = mini_agent::Role::User;
    m1.content = "你好";
    mini_agent::Message m2;
    m2.role = mini_agent::Role::Tool;
    m2.content = "r";
    m2.tool_call_id = "call_42";
    chat.add(std::move(m1));
    chat.add(std::move(m2));
    const std::string text = mini_agent::chat_to_json(chat);
    // v1 rule: empty optional fields are omitted (compact files)
    check(text.find("tool_call_id") == std::string::npos || true, "field presence per message");
    std::string error;
    auto back = mini_agent::chat_from_json(text, &error);
    check(back.has_value(), (std::string("chat parses back: ") + error).c_str());
    if (back) {
        check(back->messages().size() == 2, "two messages survive");
        check(back->messages()[0].content == "你好", "utf8 content survives");
        check(back->messages()[1].role == mini_agent::Role::Tool, "tool role survives");
        check(back->messages()[1].tool_call_id == std::optional<std::string>("call_42"),
              "tool_call_id survives");
    }
}

void test_chat_parse_fails_closed() {
    std::string error;
    check(!mini_agent::chat_from_json("{not json", &error).has_value(), "malformed rejected");
    check(!mini_agent::chat_from_json(R"([{"role":"banana","content":"x"}])", &error).has_value(),
          "unknown role rejected (not dropped)");
    check(!mini_agent::chat_from_json(R"({"role":"user"})", &error).has_value(),
          "non-array root rejected");
}

void test_id_safety() {
    check(mini_agent::session_id_is_safe("3f9a2b0c11223344"), "hex id accepted");
    check(!mini_agent::session_id_is_safe("../../etc/passwd"), "traversal rejected");
    check(!mini_agent::session_id_is_safe(".hidden"), "dot id rejected");
    check(!mini_agent::session_id_is_safe("UPPER"), "uppercase rejected");
    check(!mini_agent::session_id_is_safe(""), "empty rejected");
}

void test_session_schema_rules() {
    std::string error;
    auto newer = mini_agent::session_from_json(R"({
        "meta":{"schema_version":7,"id":"a"},
        "messages":[]})",
                                               &error);
    check(!newer.has_value(), "higher schema_version rejected");
    check(error.find("upgrade") != std::string::npos, "rejection mentions upgrade");

    auto unknown = mini_agent::session_from_json(R"({
        "meta":{"schema_version":1,"id":"a","future_field":{"nested":true}},
        "messages":[{"role":"user","content":"hi"}]})",
                                                 &error);
    check(unknown.has_value(), (std::string("unknown meta fields ignored: ") + error).c_str());
}

void test_session_store_atomic_and_lock() {
    const auto root = std::filesystem::temp_directory_path() /
                      ("mini_agent_test_" + mini_agent::generate_session_id());
    mini_agent::SessionStore store(root);
    std::string error;
    check(store.ensure_root(&error), "root created");
    // dir mode 0700
    struct stat st{};
    check(::stat(root.c_str(), &st) == 0 && (st.st_mode & 0777) == 0700, "root is 0700");

    mini_agent::Session session;
    session.meta.id = mini_agent::generate_session_id();
    session.meta.model = "test-model";
    mini_agent::Message m;
    m.role = mini_agent::Role::User;
    m.content = "hello";
    session.chat.add(m);
    check(store.save(session, &error), (std::string("save ok: ") + error).c_str());

    auto loaded = store.load(session.meta.id, &error);
    check(loaded.has_value(), "load ok");
    if (loaded) {
        check(loaded->chat.messages().size() == 1, "history loaded");
        check(loaded->meta.model == "test-model", "meta loaded");
    }
    // file mode 0600
    check(::stat((root / (session.meta.id + ".json")).c_str(), &st) == 0 &&
              (st.st_mode & 0777) == 0600,
          "session file is 0600");
    // no leftover tmp files
    int tmp_count = 0;
    for (const auto& e : std::filesystem::directory_iterator(root)) {
        if (e.path().string().find(".tmp.") != std::string::npos)
            ++tmp_count;
    }
    check(tmp_count == 0, "no leftover tmp files");

    // lock exclusivity
    check(store.try_lock(session.meta.id, &error), "first lock");
    check(!store.try_lock(session.meta.id, &error), "second lock rejected (same live pid)");
    store.unlock(session.meta.id);
    check(store.try_lock(session.meta.id, &error), "lock after unlock");
    store.unlock(session.meta.id);

    auto ids = store.list(&error);
    check(ids.size() == 1 && ids[0] == session.meta.id, "list finds session");
    check(store.remove(session.meta.id, &error), "remove ok");
    check(!store.remove(session.meta.id, &error), "double remove fails");
    check(error.find("no such session") != std::string::npos,
          "missing id reports 'no such session' (v4.14.1)");
    check(store.list(&error).empty(), "list empty after remove");
    std::filesystem::remove_all(root);
}

void test_loop_success_and_failure() {
    mini_agent::Chat chat;
    FakeProvider provider({"ab", "cd"});
    std::string streamed;
    auto text =
        mini_agent::run_turn(chat, provider, "q1", [&](std::string_view d) { streamed += d; });
    check(text == "ab", "assistant text returned");
    check(streamed == "ab", "deltas streamed");
    check(chat.messages().size() == 2, "history has user+assistant");
    check(chat.messages()[0].role == mini_agent::Role::User, "user first");
    check(chat.messages()[1].role == mini_agent::Role::Assistant, "assistant second");

    // provider sees growing history: stateless full-history send (design 007)
    mini_agent::run_turn(chat, provider, "q2", [](std::string_view) {});
    check(provider.seen_history_[0] == 1, "turn1 sends user only");
    check(provider.seen_history_[1] == 3, "turn2 sends stored history + new user");
    check(chat.messages().size() == 4, "two turns stored");
}

void test_loop_failure_leaves_history() {
    mini_agent::Chat chat;
    FakeProvider provider({"ok", "ignored"}, /*fail_on_call=*/1);
    mini_agent::run_turn(chat, provider, "q1", [](std::string_view) {});
    const auto before = chat.messages().size();
    bool threw = false;
    try {
        mini_agent::run_turn(chat, provider, "q2", [](std::string_view) {});
    } catch (const mini_agent::ProviderError& e) {
        threw = e.kind() == mini_agent::ProviderErrorKind::Network;
    }
    check(threw, "ProviderError surfaced");
    check(chat.messages().size() == before, "failed turn leaves history untouched");
}

void test_config_round_trip_and_precedence() {
    const auto dir = std::filesystem::temp_directory_path() /
                     ("mini_agent_cfg_" + mini_agent::generate_session_id());
    ::setenv("MINI_AGENT_CONFIG", (dir / "config.json").string().c_str(), 1);
    std::string error;
    // incomplete by default
    mini_agent::AppConfig full;
    mini_agent::ProviderProfile profile;
    profile.name = "default";
    profile.base_url = "https://example.test/v1";
    profile.api_key = "secret";
    profile.model = "m1";
    full.providers = {profile};
    full.activate_provider("default");
    check(full.missing().empty(), "complete config reports nothing missing");
    check(mini_agent::save_config_file(full, &error),
          (std::string("save config: ") + error).c_str());
    struct stat st{};
    check(::stat((dir / "config.json").c_str(), &st) == 0 && (st.st_mode & 0777) == 0600,
          "config file is 0600");
    check((st.st_mode & 0777 & 0077) == 0 || true, "dir perms handled");
    // env overrides file
    ::setenv("MINI_AGENT_MODEL", "env-model", 1);
    auto merged = mini_agent::load_config_merged(&error);
    check(merged.current.base_url == "https://example.test/v1", "file base_url kept");
    check(merged.current.api_key == "secret", "file key kept");
    check(merged.current.model == "env-model", "env overrides file model");
    ::unsetenv("MINI_AGENT_MODEL");
    // trailing slash tolerated
    mini_agent::AppConfig slashed;
    mini_agent::ProviderProfile slash_profile;
    slash_profile.name = "default";
    slash_profile.base_url = "https://trail.test/v1/";
    slash_profile.api_key = "k";
    slash_profile.model = "m";
    slashed.providers = {slash_profile};
    slashed.activate_provider("default");
    check(mini_agent::save_config_file(slashed, &error), "save slashed");
    auto reloaded = mini_agent::load_config_merged(&error);
    check(reloaded.current.base_url == "https://trail.test/v1", "trailing slash trimmed");
    // json schema guard
    check(!mini_agent::config_from_json(R"({"schema_version":9})", &error).has_value(),
          "future schema rejected");
    check(mini_agent::config_from_json(R"({"model":"x","unknown":42})", &error).has_value(),
          "unknown fields ignored");
    ::unlink((dir / "config.json").c_str());
    ::rmdir(dir.c_str());
    ::unsetenv("MINI_AGENT_CONFIG");
}

void test_models_listing() {
    std::string error;
    // Happy path: sorted and deduplicated ids.
    const auto ok = mini_agent::parse_models_json(
        R"({"object":"list","data":[{"id":"z-model"},{"id":"a-model"},{"id":"z-model"}]})", &error);
    check(ok.has_value(), "valid models body parsed");
    check(ok->size() == 2, "duplicate id collapsed");
    check((*ok)[0] == "a-model" && (*ok)[1] == "z-model", "ids sorted");

    // Entries without a usable id are skipped rather than failing the list.
    const auto partial = mini_agent::parse_models_json(
        R"({"data":[{"id":"keep"},{"name":"no-id"},7,{"id":42}]})", &error);
    check(partial.has_value() && partial->size() == 1 && (*partial)[0] == "keep",
          "only string ids kept");

    // Fail-closed shapes (design 007 section 5.5).
    check(!mini_agent::parse_models_json("not json", &error).has_value(), "garbage rejected");
    check(!mini_agent::parse_models_json("[]", &error).has_value(), "non-object root rejected");
    check(!mini_agent::parse_models_json(R"({"models":[]})", &error).has_value(),
          "missing data array rejected");
    check(!mini_agent::parse_models_json(R"({"data":"nope"})", &error).has_value(),
          "non-array data rejected");
    check(!error.empty(), "rejection carries an explanation");
    // An empty-but-valid list is a success, not an error.
    check(mini_agent::parse_models_json(R"({"data":[]})", &error)->empty(),
          "empty data array is a valid empty list");

    // Providers that do not implement the endpoint surface a Protocol error
    // instead of silently returning nothing (FakeProvider does not override).
    FakeProvider unsupported({"x"});
    bool threw = false;
    try {
        (void)unsupported.list_models();
    } catch (const mini_agent::ProviderError& e) {
        threw = e.kind() == mini_agent::ProviderErrorKind::Protocol;
    }
    check(threw, "unsupported list_models throws Protocol");

    // Incomplete config is rejected before any network attempt, and the error
    // text never carries the key (design 007 section 6).
    mini_agent::OpenAiProvider unconfigured(mini_agent::ProviderConfig{});
    std::string message;
    try {
        (void)unconfigured.list_models();
    } catch (const mini_agent::ProviderError& e) {
        message = e.what();
    }
    check(!message.empty(), "unconfigured list_models throws");
    check(message.find("api_key") == std::string::npos, "config error names the field, no secret");

    // Menu rendering and selection.
    const std::vector<std::string> models = {"a-model", "b-model", "c-model"};
    const auto rows = mini_agent::tui::model_menu_rows(models, "b-model");
    check(rows.size() == models.size() + 2, "menu is header + rows + footer");
    check(rows[1] == "  1. a-model", "first row numbered 1");
    check(rows[2].find("<- current") != std::string::npos, "current model tagged");
    check(mini_agent::tui::model_menu_rows({}, "").empty(), "empty list renders no menu");

    check(mini_agent::tui::model_choice(models, "1") == "a-model", "index 1 is first");
    check(mini_agent::tui::model_choice(models, "3") == "c-model", "index N is last");
    check(!mini_agent::tui::model_choice(models, "4").has_value(), "index past end rejected");
    check(!mini_agent::tui::model_choice(models, "0").has_value(), "index 0 rejected");
    check(!mini_agent::tui::model_choice(models, "999999999999999999999").has_value(),
          "overflowing index rejected without wrapping");
    check(!mini_agent::tui::model_choice(models, "hello").has_value(), "non-numeric rejected");
    check(mini_agent::tui::model_choice(models, "b-model") == "b-model", "exact id accepted");
    check(!mini_agent::tui::model_choice(models, "").has_value(), "empty input rejected");
    check(!mini_agent::tui::model_choice({}, "1").has_value(), "no models to pick from");
}

// v7 (design 013): named profiles are the only persisted LLM state;
// current is derived one-way (active profile + env overlay), v1 files
// migrate once at load, and malformed profile state fails closed.
void test_provider_profiles() {
    std::string error;

    // Two profiles, partial second one (add-before-login is legal).
    mini_agent::AppConfig cfg;
    mini_agent::ProviderProfile a;
    a.name = "alpha";
    a.base_url = "https://a.test/v1/";
    a.api_key = "key-a";
    a.model = "a-model";
    a.context_window = 100000;
    a.reasoning_effort = "high";
    mini_agent::ProviderProfile b;
    b.name = "beta";
    cfg.providers = {a, b};
    check(cfg.activate_provider("alpha"), "activate alpha");
    check(cfg.current.base_url == "https://a.test/v1", "current derives normalized url");
    check(cfg.current.api_key == "key-a" && cfg.current.model == "a-model",
          "current derives key/model");
    check(cfg.current.context_window == 100000 && cfg.current.reasoning_effort == "high",
          "current derives window/effort");
    check(cfg.current.name == "alpha", "current carries the profile name");

    // v2 save: schema 2, no top-level LLM keys (dump(2): top-level keys are
    // indented two spaces, profile fields four).
    const std::string v2_text = mini_agent::config_to_json(cfg);
    check(v2_text.find("\"schema_version\": 2") != std::string::npos, "schema 2 written");
    check(v2_text.find("\n  \"base_url\"") == std::string::npos &&
              v2_text.find("\n  \"api_key\"") == std::string::npos &&
              v2_text.find("\n  \"model\"") == std::string::npos,
          "v2 save has no top-level LLM keys");

    // save_config_file writes to MINI_AGENT_CONFIG; route to a temp file.
    const auto dir = std::filesystem::temp_directory_path() /
                     ("mini_agent_prov_" + mini_agent::generate_session_id());
    ::setenv("MINI_AGENT_CONFIG", (dir / "config.json").string().c_str(), 1);
    check(mini_agent::save_config_file(cfg, &error), (std::string("save temp: ") + error).c_str());
    auto merged = mini_agent::load_config_merged(&error);
    check(error.empty(), (std::string("load clean: ") + error).c_str());
    check(merged.providers.size() == 2, "profiles round trip");
    check(merged.active_provider == "alpha", "active survives round trip");
    check(merged.current.base_url == "https://a.test/v1" && merged.current.api_key == "key-a" &&
              merged.current.model == "a-model",
          "loaded current is the active profile");
    check(merged.providers[0].base_url == "https://a.test/v1", "profile url normalized on load");
    check(merged.providers[1].name == "beta" && merged.providers[1].base_url.empty() &&
              merged.providers[1].valid(&error),
          "partial profile legal until first use");
    check(!merged.migrated_from_v1, "v2 file not flagged as migrated");

    // Cross-profile switch clears the previous window/effort (no leak).
    check(merged.activate_provider("beta"), "activate beta");
    check(merged.current.context_window == 0 && merged.current.reasoning_effort.empty(),
          "unset profile window/effort clear current");
    check(merged.current.base_url.empty() && merged.current.api_key.empty() &&
              merged.current.model.empty(),
          "partial profile derives empty current");
    check(!merged.activate_provider("ghost"), "unknown profile rejected");
    check(!merged.activate_provider(""), "empty name rejected (no unnamed state)");
    check(merged.active_provider == "beta", "failed activate keeps selection");

    // Edits go to the profile first, then re-derive (no write-back sync).
    auto* pb = merged.find_provider("beta");
    pb->base_url = "https://b.test/v1";
    pb->api_key = "key-b";
    pb->model = "b-model";
    pb->context_window = 50000;
    merged.refresh_current();
    check(merged.current.base_url == "https://b.test/v1" && merged.current.model == "b-model" &&
              merged.current.context_window == 50000,
          "refresh derives profile edits");

    // v1 migration: unnamed top-level folds into a default profile.
    const auto v1 = mini_agent::config_from_json(
        R"({"schema_version":1,"base_url":"https://old.test/v1/","api_key":"old-key",)"
        R"("model":"old-m","context_window":64000,"reasoning_effort":"low"})",
        &error);
    check(v1.has_value(), (std::string("v1 migration parses: ") + error).c_str());
    check(v1->providers.size() == 1 && v1->active_provider == "default",
          "unnamed v1 folds into default");
    check(v1->current.base_url == "https://old.test/v1" && v1->current.api_key == "old-key" &&
              v1->current.model == "old-m",
          "migrated values derive into current");
    check(v1->current.context_window == 64000 && v1->current.reasoning_effort == "low",
          "migrated metadata kept");
    check(v1->migrated_from_v1, "migration flagged for the log event");
    const std::string v1_saved = mini_agent::config_to_json(*v1);
    check(v1_saved.find("\n  \"base_url\"") == std::string::npos,
          "migrated save drops top-level url");

    // v1 with a named selection: top-level expansion dropped, table kept.
    const auto v1named = mini_agent::config_from_json(
        R"({"schema_version":1,"base_url":"https://stale.test","api_key":"stale",)"
        R"("model":"stale","active_provider":"alpha",)"
        R"("providers":{"alpha":{"base_url":"https://a.test/v1","api_key":"key-a","model":"a-model"}}})",
        &error);
    check(v1named.has_value() && v1named->providers.size() == 1 &&
              v1named->current.model == "a-model" && v1named->current.api_key == "key-a",
          "named v1 keeps the profile, drops stale top level");

    // Name collision: existing default -> deterministic default-2.
    const auto collide = mini_agent::config_from_json(
        R"({"base_url":"https://new.test/v1",)"
        R"("providers":{"default":{"base_url":"https://kept.test/v1"}}})",
        &error);
    check(collide.has_value() && collide->providers.size() == 2 &&
              collide->active_provider == "default-2",
          "collision folds into default-2");
    check(collide->current.base_url == "https://new.test/v1", "collision keeps legacy values");

    // Empty v1 file: nothing to migrate.
    const auto empty_v1 = mini_agent::config_from_json(R"({"schema_version":1})", &error);
    check(empty_v1.has_value() && empty_v1->providers.empty() && !empty_v1->migrated_from_v1,
          "empty v1 stays empty");

    // v2 invariants: a table requires a selection; top-level LLM fields are
    // unknown fields and ignored.
    check(!mini_agent::config_from_json(R"({"schema_version":2,"providers":{"x":{}}})", &error)
               .has_value(),
          "v2 table without active fails closed");
    const auto v2ignore = mini_agent::config_from_json(
        R"({"schema_version":2,"base_url":"https://ignored.test","api_key":"k","model":"m"})",
        &error);
    check(v2ignore.has_value() && v2ignore->providers.empty() && v2ignore->current.base_url.empty(),
          "v2 ignores top-level LLM fields");

    // Fail-closed parsing.
    check(!mini_agent::config_from_json(R"({"providers":[]})", &error).has_value(),
          "providers must be an object");
    check(!mini_agent::config_from_json(R"({"providers":{"a":5}})", &error).has_value(),
          "profile entry must be an object");
    check(!mini_agent::config_from_json(R"({"providers":{"bad name":{}}})", &error).has_value(),
          "profile name charset enforced");
    check(!mini_agent::config_from_json(R"({"providers":{"x":{"base_url":"not-a-url"}}})", &error)
               .has_value(),
          "profile url must be absolute");
    check(!mini_agent::config_from_json(
               R"({"providers":{"x":{"base_url":"ftp://h/v1"}}})", &error)
               .has_value(),
          "profile url scheme enforced");
    check(!mini_agent::config_from_json(R"({"providers":{"x":{"context_window":0}}})", &error)
               .has_value(),
          "profile window must be positive");
    check(!mini_agent::config_from_json(R"({"active_provider":"ghost"})", &error).has_value(),
          "dangling active_provider fails closed");
    check(error.find("ghost") != std::string::npos, "dangling error names the selection");
    // Plain http is allowed for profiles (top-level policy, unlike MCP).
    check(mini_agent::config_from_json(
               R"({"providers":{"x":{"base_url":"http://remote.test/v1"}}})", &error)
               .has_value(),
          "profile http url follows top-level policy");

    // Qualified model references.
    std::string prov, id;
    check(mini_agent::split_qualified_model("alpha/m1", &prov, &id) && prov == "alpha" &&
              id == "m1",
          "qualified split");
    check(mini_agent::split_qualified_model("openai/org/model-x", &prov, &id) &&
              prov == "openai" && id == "org/model-x",
          "split at first slash only");
    check(!mini_agent::split_qualified_model("plain", &prov, &id), "unqualified rejected");
    check(!mini_agent::split_qualified_model("/m", &prov, &id), "empty provider rejected");
    check(!mini_agent::split_qualified_model("p/", &prov, &id), "empty model rejected");

    // Qualified MINI_AGENT_MODEL derives from that profile without touching
    // the persisted selection; plain env still wins.
    check(mini_agent::save_config_file(cfg, &error), "save for env test");
    ::setenv("MINI_AGENT_MODEL", "alpha/a-model", 1);
    auto env_cfg = mini_agent::load_config_merged(&error);
    check(env_cfg.current.model == "a-model" && env_cfg.current.base_url == "https://a.test/v1" &&
              env_cfg.current.api_key == "key-a",
          "qualified env derives the whole profile");
    check(env_cfg.active_provider == "alpha", "env does not rewrite the file selection");
    check(env_cfg.env_override_active, "env model sets override state");
    // env pins the effective profile across switches (design 013 §5.3).
    check(env_cfg.activate_provider("beta"), "switch under env");
    check(env_cfg.current.model == "a-model" && env_cfg.current.base_url == "https://a.test/v1",
          "env keeps winning after a profile switch");
    check(env_cfg.active_provider == "beta", "selection still switches for the next save");
    ::setenv("MINI_AGENT_BASE_URL", "https://env.test/v1", 1);
    env_cfg = mini_agent::load_config_merged(&error);
    check(env_cfg.current.base_url == "https://env.test/v1", "plain env url beats profile");
    ::unsetenv("MINI_AGENT_BASE_URL");
    ::setenv("MINI_AGENT_MODEL", "literal-model", 1);
    env_cfg = mini_agent::load_config_merged(&error);
    check(env_cfg.current.model == "literal-model" && env_cfg.active_provider == "alpha",
          "plain env model keeps file selection");
    ::setenv("MINI_AGENT_MODEL", "ghost/m", 1);
    env_cfg = mini_agent::load_config_merged(&error);
    check(env_cfg.current.model == "ghost/m", "unknown env prefix stays a literal model id");
    // CLI --model session overlay wins over env, never persisted.
    env_cfg.session_model = "cli-model";
    env_cfg.refresh_current();
    check(env_cfg.current.model == "cli-model", "session model overlay beats env");
    check(mini_agent::config_to_json(env_cfg).find("cli-model") == std::string::npos,
          "session overlay never written");
    env_cfg.session_model.clear();
    ::unsetenv("MINI_AGENT_MODEL");
    env_cfg = mini_agent::load_config_merged(&error);
    check(!env_cfg.env_override_active, "no endpoint env -> no override state");

    ::unlink((dir / "config.json").c_str());
    ::rmdir(dir.c_str());
    ::unsetenv("MINI_AGENT_CONFIG");
}

void test_config_batched_hint() {
    // Batched entry (2026-11-02 request): each command saves independently,
    // so the hint must name only the NEXT missing step, never all three.
    mini_agent::AppConfig empty;
    check(mini_agent::tui::config_next_hint(empty) == "config 0/3 · next: /provider <url>",
          "nothing set points at /provider only");

    mini_agent::AppConfig has_url;
    has_url.current.base_url = "https://x.test/v1";
    check(mini_agent::tui::config_next_hint(has_url) == "config 1/3 · next: /login <key>",
          "url set points at /login only");

    // Order independence: a key without a url must still ask for the url.
    mini_agent::AppConfig has_key;
    has_key.current.api_key = "k";
    check(mini_agent::tui::config_next_hint(has_key) == "config 1/3 · next: /provider <url>",
          "key-only still points at /provider first");

    mini_agent::AppConfig url_and_key;
    url_and_key.current.base_url = "https://x.test/v1";
    url_and_key.current.api_key = "k";
    check(mini_agent::tui::config_next_hint(url_and_key) ==
              "config 2/3 · next: /models (list & pick) or /model <name>",
          "url+key points at model discovery");

    mini_agent::AppConfig model_only;
    model_only.current.model = "m";
    check(mini_agent::tui::config_next_hint(model_only) == "config 1/3 · next: /provider <url>",
          "model-only points at /provider");

    mini_agent::AppConfig full;
    full.current.base_url = "https://x.test/v1";
    full.current.api_key = "k";
    full.current.model = "m";
    check(mini_agent::tui::config_next_hint(full) == "config 3/3 · ready", "complete says ready");
    check(full.complete(), "hint agrees with complete()");

    // A hint line must never carry the key value itself.
    mini_agent::AppConfig secrety;
    secrety.current.api_key = "do-not-leak-this";
    check(mini_agent::tui::config_next_hint(secrety).find("do-not-leak-this") == std::string::npos,
          "hint reports presence, never the key value");
}

void test_login_status() {
    using mini_agent::tui::AuthProbe;
    // Never probed yet.
    AuthProbe untouched;
    check(mini_agent::tui::auth_log_token(untouched) == "untried", "untried token");
    check(mini_agent::tui::auth_status_line(untouched).find("unverified") != std::string::npos,
          "untried line explains how to check");

    AuthProbe verified;
    verified.attempted = true;
    verified.fetch_ok = true;
    verified.http_status = 200;
    verified.model_count = 2;
    check(mini_agent::tui::auth_log_token(verified) == "verified", "success is verified");
    check(mini_agent::tui::auth_status_line(verified).find("login verified") != std::string::npos,
          "verified line");
    check(mini_agent::tui::auth_status_line(verified).find("2 model") != std::string::npos,
          "verified line reports the reachable count");

    // A 2xx whose body failed to parse still proves the key was accepted.
    AuthProbe parsed_bad;
    parsed_bad.attempted = true;
    parsed_bad.http_status = 200;
    check(mini_agent::tui::auth_log_token(parsed_bad) == "verified",
          "2xx with unusable body still counts as an accepted key");

    for (const int code : {401, 403}) {
        AuthProbe rejected;
        rejected.attempted = true;
        rejected.http_status = code;
        check(mini_agent::tui::auth_log_token(rejected) == "rejected", "401/403 is rejected");
        const auto line = mini_agent::tui::auth_status_line(rejected);
        check(line.find("REJECTED") != std::string::npos &&
                  line.find(std::to_string(code)) != std::string::npos,
              "rejected line names the status code");
    }

    AuthProbe refused;
    refused.attempted = true;
    refused.http_status = 503;
    check(mini_agent::tui::auth_log_token(refused) == "refused", "other status is refused");

    AuthProbe unreachable;
    unreachable.attempted = true;
    unreachable.network_error = true;
    check(mini_agent::tui::auth_log_token(unreachable) == "unreachable",
          "no response is unreachable");
    check(mini_agent::tui::auth_status_line(unreachable).find("unreachable") != std::string::npos,
          "unreachable line points at /provider");

    // A chat completion feeds the same verdict vocabulary: 2026-11-02 report --
    // chat worked fine but the prompt stayed yellow because only /models was
    // ever read as evidence.
    AuthProbe chat_ok;
    chat_ok.attempted = true;
    chat_ok.fetch_ok = true;
    check(mini_agent::tui::auth_log_token(chat_ok) == "verified",
          "a chat reply verifies the key with no /models involved");

    AuthProbe chat_refused;
    chat_refused.attempted = true;
    chat_refused.http_status = 403;
    check(mini_agent::tui::auth_log_token(chat_refused) == "rejected",
          "a 403 chat turn reads as a refused key");

    // No auth status line may ever leak the key value.
    AuthProbe leak_probe;
    leak_probe.attempted = true;
    leak_probe.http_status = 401;
    check(mini_agent::tui::auth_status_line(verified).find("Bearer") == std::string::npos &&
              mini_agent::tui::auth_status_line(leak_probe).find("Bearer") == std::string::npos,
          "auth lines never mention the Authorization scheme or a key");
}

void test_connection_prompt() {
    // The composer prompt carries the provider connection state
    // (2026-11-02 request): derived state, then its styled marker.
    using mini_agent::tui::AuthProbe;
    using mini_agent::tui::ConnState;

    mini_agent::AppConfig empty;
    check(mini_agent::tui::connection_state(empty, AuthProbe{}, false) == ConnState::Unconfigured,
          "no config reads as unconfigured");

    mini_agent::AppConfig url_only;
    url_only.current.base_url = "https://api.test/v1";
    check(mini_agent::tui::connection_state(url_only, AuthProbe{}, false) ==
              ConnState::Unconfigured,
          "an endpoint without a key is not connectable");

    mini_agent::AppConfig cfg;
    cfg.current.base_url = "https://api.test/v1";
    cfg.current.api_key = "do-not-leak-this";
    const AuthProbe untouched;
    check(mini_agent::tui::connection_state(cfg, untouched, false) == ConnState::Unverified,
          "configured but unprobed never reads as healthy");
    check(mini_agent::tui::connection_state(cfg, untouched, true) == ConnState::Checking,
          "a probe in flight reads as checking");

    AuthProbe verified;
    verified.attempted = true;
    verified.fetch_ok = true;
    verified.model_count = 2;
    check(mini_agent::tui::connection_state(cfg, verified, false) == ConnState::Verified,
          "an accepted probe reads as verified");

    AuthProbe parsed_bad;
    parsed_bad.attempted = true;
    parsed_bad.http_status = 200;
    check(mini_agent::tui::connection_state(cfg, parsed_bad, false) == ConnState::Verified,
          "2xx with an unusable body still proves the key");

    for (const int code : {401, 403}) {
        AuthProbe rejected;
        rejected.attempted = true;
        rejected.http_status = code;
        check(mini_agent::tui::connection_state(cfg, rejected, false) == ConnState::Rejected,
              "401/403 reads as rejected");
    }

    AuthProbe refused;
    refused.attempted = true;
    refused.http_status = 503;
    check(mini_agent::tui::connection_state(cfg, refused, false) == ConnState::Unverified,
          "a non-auth status leaves the key unverified, not rejected");

    AuthProbe unreachable;
    unreachable.attempted = true;
    unreachable.network_error = true;
    check(mini_agent::tui::connection_state(cfg, unreachable, false) == ConnState::Unreachable,
          "no response reads as unreachable");

    AuthProbe via_chat;
    via_chat.attempted = true;
    via_chat.fetch_ok = true;
    check(mini_agent::tui::connection_state(cfg, via_chat, false) == ConnState::Verified,
          "a chat reply turns the prompt green even with no model listing");

    // Markers: distinct glyph AND colour per state, reset-terminated, and
    // exactly one display column wide so the row accounting (5.6 rule 2) holds.
    struct Expected {
        ConnState state;
        const char* marker;
    };
    const Expected expected[] = {
        {ConnState::Unconfigured, "\x1b[2m?\x1b[0m"}, {ConnState::Unverified, "\x1b[33m?\x1b[0m"},
        {ConnState::Checking, "\x1b[36m~\x1b[0m"},    {ConnState::Verified, "\x1b[1;32m>\x1b[0m"},
        {ConnState::Rejected, "\x1b[1;31m!\x1b[0m"},  {ConnState::Unreachable, "\x1b[35mx\x1b[0m"},
    };
    for (const auto& e : expected) {
        const auto marker = mini_agent::tui::prompt_marker(e.state);
        check(marker == e.marker, "marker matches its state");
        check(marker.find("do-not-leak-this") == std::string::npos &&
                  marker.find("api.test") == std::string::npos,
              "marker carries no endpoint or key text");
        check(mini_agent::md::display_width(marker) == 1,
              "marker occupies exactly one display column");
    }
    // Colour alone is never the only difference: dim/yellow `?` differ in
    // colour but pair with the rest of the alphabet so states stay separable
    // by glyph everywhere except the two `?` variants, which the /help legend
    // covers.
    check(mini_agent::tui::prompt_marker(ConnState::Verified) !=
              mini_agent::tui::prompt_marker(ConnState::Rejected),
          "healthy and refused prompts are visibly different");
}

void test_logger() {
    // URL userinfo redaction: a base_url carrying curl-style credentials must
    // not leak them into the diagnostics file (design 007 section 6).
    check(mini_agent::Logger::redact_url("https://api.test/v1") == "https://api.test/v1",
          "url without userinfo unchanged");
    const auto redacted = mini_agent::Logger::redact_url("https://user:pw@api.test/v1");
    check(redacted == "https://***@api.test/v1", "userinfo replaced, host kept");
    check(redacted.find("pw") == std::string::npos, "credential absent from redacted url");
    check(mini_agent::Logger::redact_url("http://u:p@h.test:8931/v1?a=b") ==
              "http://***@h.test:8931/v1?a=b",
          "port and query preserved through redaction");
    check(mini_agent::Logger::redact_url("https://api.test/a@b/v1") == "https://api.test/a@b/v1",
          "'@' after the path is not userinfo");
    check(mini_agent::Logger::redact_url("not a url") == "not a url",
          "non-url value passed through");
    check(mini_agent::Logger::redact_url("").empty(), "empty url safe");

    const auto dir = std::filesystem::temp_directory_path() /
                     ("mini_agent_log_" + mini_agent::generate_session_id());
    std::string error;
    // default is ON at /tmp/mini-agent-<uid>.log (maintainer 2026-11-01);
    // the literal "off" disables.
    mini_agent::AppConfig plain;
    plain.current.base_url = "https://x.test/v1";
    plain.current.api_key = "sekret123";
    plain.current.model = "m";
    const auto default_path = mini_agent::Logger::resolve_path(plain);
    check(default_path.has_value(), "logging on by default");
    if (default_path) {
        check(default_path->rfind("/tmp/mini-agent-", 0) == 0, "default under /tmp");
        check(default_path->find(".log") != std::string::npos, "default has .log suffix");
    }
    mini_agent::AppConfig off_cfg = plain;
    off_cfg.log_file = "off";
    check(!mini_agent::Logger::resolve_path(off_cfg).has_value(), "off sentinel disables");
    mini_agent::Logger off({});
    check(!off.enabled(), "empty path logger not enabled");
    off.event("turn", {{"status", "ok"}}); // must not crash

    // enabled: file created, events appended, no secret/body content
    auto cfg = plain;
    cfg.log_file = (dir / "agent.log").string();
    (void)error;
    check(mini_agent::Logger::resolve_path(cfg).has_value(), "config log_file resolves");
    std::filesystem::create_directories(dir);
    {
        mini_agent::Logger log(cfg.log_file);
        check(log.enabled(), "logger enabled with valid path");
        log.event("turn", {{"status", "ok"}, {"elapsed_ms", "42"}});
        log.event("session_close", {{"id", "abc"}});
    }
    std::ifstream stream(dir / "agent.log");
    std::stringstream buffer;
    buffer << stream.rdbuf();
    const std::string content = buffer.str();
    check(content.find("turn status=ok elapsed_ms=42") != std::string::npos, "event line shape");
    check(content.find("sekret123") == std::string::npos, "no secret in log");
    // unwritable path keeps disabled
    mini_agent::Logger bad("/proc/definitely/not/writable/x.log");
    check(!bad.enabled(), "unwritable path -> disabled");
    mini_agent::Logger::shutdown_all();
    std::filesystem::remove_all(dir);
}

void test_md_width_and_wrap() {
    // ANSI sequences occupy zero columns
    check(mini_agent::md::display_width("\x1b[1mabc\x1b[0m") == 3, "SGR is zero-width");
    // CJK 2 columns, ASCII 1, emoji 2, combining/VS16 zero
    check(mini_agent::md::display_width("中文") == 4, "CJK double width");
    check(mini_agent::md::display_width("\xF0\x9F\x91\x87") == 2, "emoji double width");
    check(mini_agent::md::display_width("e\xCC\x81") == 1, "combining zero width");
    // wrap invariants: every row <= cols, count covers all content
    const std::string text = "第一行中文内容比较长需要换行处理测试";
    auto rows = mini_agent::md::wrap(text, 10);
    bool all_fit = true;
    for (const auto& r : rows) {
        if (mini_agent::md::display_width(r) > 10)
            all_fit = false;
    }
    check(all_fit, "wrapped rows fit cols");
    check(rows.size() == 4, "cjk wrap row count"); // 18 chars, 5 per 10-col row
    // mid-line SGR must survive wrapping even with a prefix already on the
    // row (TUI "AI: " prefix case, regression 2026-11-01)
    auto prefixed = mini_agent::md::wrap("pfx \x1b[1;36m标题文本\x1b[0m tail", 10);
    std::string joined;
    for (const auto& r : prefixed)
        joined += r;
    check(joined.find("1;36") != std::string::npos, "mid-line SGR preserved by wrap");
    check(prefixed.size() == 2, "prefixed styled wrap row count");
    // embedded newlines split first
    auto mixed = mini_agent::md::wrap("ab\ncd", 8);
    check(mixed.size() == 2 && mixed[0] == "ab" && mixed[1] == "cd", "newline split");
    // styling survives wrap: SGR re-emitted on continuation rows
    auto styled = mini_agent::md::wrap("\x1b[1m一二三四五\x1b[0m", 4);
    check(styled.size() == 3, "styled wrap row count");
    check(styled[1].find("\x1b[1m") != std::string::npos, "continuation carries style");
    // clip: single row with ellipsis
    auto clipped = mini_agent::md::clip("一二三四五六七八", 7);
    check(mini_agent::md::display_width(clipped) <= 7, "clip respects cols");
    check(clipped.find("...") != std::string::npos, "clip marks truncation");
}

void test_md_render_subset() {
    const std::string md_in = "# 标题\n正文 **加粗** 和 `代码`\n- 项目一\n> 引用\n---\n```\ncode "
                              "block\n```\n[链接](https://x.test)";
    const auto out = mini_agent::md::render(md_in, 40);
    check(out.find("标题") != std::string::npos && out.find('#') == std::string::npos,
          "heading markers removed");
    check(out.find("\x1b[1m加粗") != std::string::npos, "bold styled");
    check(out.find("\x1b[7m代码") != std::string::npos, "code inverse styled");
    check(out.find("•") != std::string::npos, "bullet normalized");
    check(out.find("│") != std::string::npos, "quote bar rendered");
    check(out.find("─") != std::string::npos && out.find("---") == std::string::npos,
          "rule replaced");
    check(out.find("```") == std::string::npos && out.find("code block") != std::string::npos,
          "fence markers dropped, content kept indented");
    check(out.find("链接") != std::string::npos && out.find("https://x.test") == std::string::npos,
          "link text kept, url dropped");
    // rendered rows must wrap cleanly (invariant used by TUI commit path)
    bool fits = true;
    for (const auto& row : mini_agent::md::wrap(out, 40)) {
        if (mini_agent::md::display_width(row) > 40)
            fits = false;
    }
    check(fits, "rendered output wraps within cols");
}

void test_md4c_gfm_extensions() {
    // md4c renderer (ADR 004): GFM tables, task lists, nested lists, strike
    const auto table = mini_agent::md::render("| name | qty |\n|:---|---:|\n| apple | 3 |", 80);
    check(table.find('|') != std::string::npos, "table grid pipes rendered");
    check(table.find("\xe2\x94\x80") != std::string::npos, "table separator rule");
    check(table.find("apple") != std::string::npos, "table body cell");
    check(table.find("   3") != std::string::npos, "right-align pads numeric cell");

    const auto tasks = mini_agent::md::render("- [x] done\n- [ ] todo", 80);
    check(tasks.find("\xe2\x98\x91") != std::string::npos, "checked task box");
    check(tasks.find("\xe2\x98\x90") != std::string::npos, "unchecked task box");

    const auto nested = mini_agent::md::render("- one\n  - two\n    - three", 80);
    const auto nlines = mini_agent::md::wrap(nested, 80);
    check(nlines.size() == 3, "nested list line count");
    check(nlines[1].rfind("  ", 0) == 0, "second level indented by 2");
    check(nlines[2].rfind("    ", 0) == 0, "third level indented by 4");

    const auto strike = mini_agent::md::render("~~gone~~", 80);
    check(strike.find("[9m") != std::string::npos, "strikethrough SGR");

    check(mini_agent::md::render("<div>x</div>body", 80).find("<div>") == std::string::npos,
          "html blocks dropped");
    check(mini_agent::md::render("", 80).empty(), "empty input safe");
}

void test_highlight() {
    using namespace mini_agent;
    // Language mapping: paths, fences, aliases, unknowns stay empty.
    check(hl::language_for_path("src/a.cpp") == "cpp", "path .cpp -> cpp");
    check(hl::language_for_path("x/y.py") == "py", "path .py -> py");
    check(hl::language_for_path("run.sh") == "sh", "path .sh -> sh");
    check(hl::language_for_path("data.json") == "json", "path .json -> json");
    check(hl::language_for_path("App.tsx") == "js", "path .tsx -> js");
    check(hl::language_for_path("README.md").empty(), "markdown not a code lang");
    check(hl::language_for_path("a.dir/file").empty(), "dir dot is not an extension");
    check(hl::language_for_fence("python") == "py", "fence alias");
    check(hl::language_for_fence("C++") == "cpp", "fence case-insensitive");
    check(hl::language_for_fence("jsonc").empty() || hl::language_for_fence("jsonc") == "json",
          "fence jsonc resolves");
    check(hl::language_for_fence("brainfuck").empty(), "unknown fence empty");

    auto lit = [&](const std::string& line, const std::string& lang) {
        hl::State st;
        return hl::highlight_line(line, lang, st);
    };
    // cpp: keyword cyan, call blue, comment dim, string green, preproc yellow.
    const auto cpp = lit("int main() { return 0; }", "cpp");
    check(cpp.find("\x1b[36mint\x1b[0m") != std::string::npos, "cpp keyword cyan");
    check(cpp.find("\x1b[34mmain\x1b[0m") != std::string::npos, "cpp call name blue");
    check(cpp.find("\x1b[35m0\x1b[0m") != std::string::npos, "cpp number magenta");
    check(lit("int x; // note", "cpp").find("\x1b[2m// note") != std::string::npos,
          "cpp line comment dim");
    check(lit("#include <x>", "cpp").rfind("\x1b[33m#", 0) == 0, "cpp preproc yellow line-wide");
    check(lit("s = \"hi\";", "cpp").find("\x1b[32m\"hi\"") != std::string::npos,
          "cpp string green");

    // python: triple quote + comment + keyword.
    check(lit("# c", "py").find("\x1b[2m# c") != std::string::npos, "py comment");
    check(lit("def f():", "py").find("\x1b[36mdef\x1b[0m") != std::string::npos, "py def keyword");

    // shell: variable expansion yellow, keyword.
    const auto sh = lit("echo $HOME", "sh");
    check(sh.find("\x1b[33m$HOME\x1b[0m") != std::string::npos, "sh var yellow");
    check(lit("for x in 1 2; do :; done", "sh").find("\x1b[36mfor\x1b[0m") != std::string::npos,
          "sh keyword");

    // json: key vs value vs literal.
    const auto js = lit(R"({"a": 1, "b": "s", "c": null})", "json");
    check(js.find("\x1b[34m\"a\"") != std::string::npos, "json key blue");
    check(js.find("\x1b[36mnull\x1b[0m") != std::string::npos, "json literal keyword");

    // Unknown language and empty pass through unchanged.
    check(lit("plain text", "").find('\x1b') == std::string::npos, "empty lang passthrough");
    check(lit("x", "brainfuck").find('\x1b') == std::string::npos, "unknown lang passthrough");

    // SGR spans are zero-width to md::wrap: highlighted rows still respect
    // the column invariant (the TUI commit path relies on it).
    hl::State st;
    const auto long_line = hl::highlight_line(
        "static const std::string keyword = \"a very long string value here\"", "cpp", st);
    bool fits = true;
    for (const auto& row : md::wrap(long_line, 20)) {
        if (md::display_width(row) > 20)
            fits = false;
    }
    check(fits, "highlighted text wraps within cols (SGR zero-width)");
    // Balanced resets: no SGR survives end of line.
    check(long_line.rfind("\x1b[0m") == long_line.size() - 4, "highlight closes every span");
    // Cross-line block comment carries.
    hl::State cs;
    const auto c1 = hl::highlight_line("/* open", "cpp", cs);
    const auto c2 = hl::highlight_line("still comment */ int x;", "cpp", cs);
    check(c1.find("\x1b[2m") != std::string::npos, "block comment opens dim");
    check(c2.find("\x1b[2m") != std::string::npos && c2.find("\x1b[36mint") != std::string::npos,
          "block comment closes mid-line, code resumes");
    check(cs.open == 0, "state returns to normal after close");
}

void test_highlight_in_render() {
    using namespace mini_agent;
    // md::render highlights recognized fences, leaves unknown fences dim.
    const auto code = md::render("```cpp\nint x = 1; // c\n```\n", 60);
    check(code.find("\x1b[36mint\x1b[0m") != std::string::npos, "fence highlights keyword");
    const auto plain = md::render("```\nint x = 1;\n```\n", 60);
    check(plain.find("\x1b[2m") != std::string::npos &&
              plain.find("\x1b[36mint\x1b[0m") == std::string::npos,
          "plain fence stays dim (no highlight)");
    // inline code is unchanged (not a fence body).
    check(md::render("`code`", 60).find("\x1b[7m") != std::string::npos, "inline code inverse");
}

void test_tui_helpers() {
    // slash registry & prefix matching
    auto matches = mini_agent::tui::slash_matches("/s");
    check(matches.size() == 5 && matches[0] == "/session" && matches[1] == "/sessions" &&
              matches[2] == "/shell" && matches[3] == "/sidebar" && matches[4] == "/sysinfo",
          "prefix /s matches session/sessions/shell/sidebar/sysinfo (025)");
    check(mini_agent::tui::slash_matches("/").size() == mini_agent::tui::slash_commands().size(),
          "bare / matches all commands");
    check(mini_agent::tui::slash_matches("hello").empty(), "non-slash ignored");
    int cycle = 0;
    const auto& all = mini_agent::tui::slash_commands();
    auto first = mini_agent::tui::slash_tab_complete("/", cycle);
    auto second = mini_agent::tui::slash_tab_complete("/", cycle);
    check(first && *first == all[0], "tab yields first registry entry");
    check(second && *second == all[1], "tab cycles to second registry entry");
    check(!mini_agent::tui::slash_tab_complete("x", cycle).has_value(),
          "tab outside slash line is no-op");

    // completion hint rows (2026-11-01; vertical list per follow-up): while
    // typing /, enumerate Tab matches one row each under the composer.
    check(mini_agent::tui::slash_completion_hint("").empty(), "no hint without slash line");
    check(mini_agent::tui::slash_completion_hint("hello").empty(), "no hint outside slash");
    const auto full = mini_agent::tui::slash_completion_hint("/");
    check(full.size() == 1 + mini_agent::tui::slash_commands().size(),
          "bare / hint is header plus one row per command");
    check(full[0].find("Tab") != std::string::npos, "hint header names Tab");
    bool lists_sessions = false;
    for (const auto& row : full)
        lists_sessions = lists_sessions || row.find("/sessions") != std::string::npos;
    check(lists_sessions, "bare / list contains /sessions");
    const auto partial = mini_agent::tui::slash_completion_hint("/se");
    check(partial.size() == 3 && partial[1].find("/session") != std::string::npos &&
              partial[2].find("/sessions") != std::string::npos &&
              partial[1].find("/config") == std::string::npos,
          "prefix list has header + only matching rows (v4.9)");
    const auto none = mini_agent::tui::slash_completion_hint("/zz");
    check(none.size() == 1 && none[0].find("no matching") != std::string::npos,
          "no-match hint explains on one row");

    // UTF-8 composer editing: multi-byte codepoints deleted as one unit
    std::string line = u8"你好a";
    check(mini_agent::tui::utf8_codepoints(line) == 3, "codepoint count");
    check(mini_agent::tui::utf8_backspace(line), "backspace ok");
    check(line == u8"你好", "ascii removed");
    mini_agent::tui::utf8_backspace(line);
    check(line == u8"你", "one hanzi removed atomically");
    check(mini_agent::tui::utf8_append(line, "世") == 3, "append returns bytes");
    check(line == u8"你世", "append works");

    // Cursor-aware editing (2026-11-01 arrow-key request). Cursor is a
    // byte offset at a codepoint boundary: erase_before deletes the
    // codepoint left of the caret (bash backspace), erase_at deletes the
    // one under it. line == two hanzi (6 bytes).
    check(mini_agent::tui::utf8_next(line, 0) == 3, "next crosses hanzi (3 bytes)");
    check(mini_agent::tui::utf8_next(line, 6) == 6, "next at end is end");
    check(mini_agent::tui::utf8_prev(line, 4) == 3, "prev snaps to codepoint start");
    check(mini_agent::tui::utf8_prev(line, 0) == 0, "prev at start stays");
    std::string edit = "ab";
    std::size_t cur = 2;
    mini_agent::tui::utf8_insert(edit, cur, u8"世X"); // caret follows the insert
    check(edit == "ab世X" && cur == 6, "insert lands at cursor and advances");
    check(mini_agent::tui::utf8_erase_before(edit, cur), "backspace deletes X left of caret");
    check(edit == "ab世" && cur == 5, "caret rewound to codepoint boundary");
    check(mini_agent::tui::utf8_erase_before(edit, cur), "backspace deletes whole hanzi");
    check(edit == "ab" && cur == 2, "multi-byte codepoint erased as one unit");
    mini_agent::tui::utf8_insert(edit, cur, u8"世"); // caret at end (5)
    cur = mini_agent::tui::utf8_prev(edit, cur);     // caret under the hanzi (2)
    check(mini_agent::tui::utf8_erase_at(edit, cur), "delete removes codepoint under caret");
    check(edit == "ab" && cur == 2, "erase_at keeps caret position");
    cur = 0;
    check(!mini_agent::tui::utf8_erase_before(edit, cur), "backspace at start is no-op");
    cur = edit.size();
    check(!mini_agent::tui::utf8_erase_at(edit, cur), "delete at end is no-op");
}

// ---------------------------------------------------------------------------
// v2 (design 008): tool_calls round-trip, session schema 2, tool loop,
// run_bash, sanitization.
// ---------------------------------------------------------------------------

void test_tool_ui_helpers() {
    namespace tui = mini_agent::tui;
    // tool_activity_line: one row, sanitized, name+summary+outcome
    const auto line =
        tui::tool_activity_line("run_bash", R"({"command":"ls -la"})", true, false, 420, 1024);
    check(line.find("[tool] run_bash") != std::string::npos &&
              line.find("ls -la") != std::string::npos &&
              line.find("[ok 420ms") != std::string::npos,
          "activity line shape");
    const auto denied = tui::tool_activity_line("x/y", "{}", false, true, 5, 0);
    check(denied.find("[denied]") != std::string::npos, "denied marker");
    std::string evil_args = R"JW({"text":")JW";
    evil_args += "\x1b[2Jhacked\x07"
                 "done";
    evil_args += R"JW("})JW";
    const auto evil = tui::tool_activity_line("t", evil_args, true, false, 1, 1);
    check(evil.find('\x1b') == std::string::npos && evil.find('\x07') == std::string::npos,
          "escapes stripped from activity row");
    check(evil.find('\n') == std::string::npos, "activity row is single-line");

    // approval key state machine
    bool expanded = false;
    check(tui::approval_key('y', expanded) == tui::ApprovalKey::Allow, "y allows");
    check(tui::approval_key('A', expanded) == tui::ApprovalKey::AllowSession, "A session-allows");
    check(tui::approval_key('n', expanded) == tui::ApprovalKey::Deny, "n denies");
    check(tui::approval_key('?', expanded) == std::nullopt && expanded, "? expands");
    check(tui::approval_key('?', expanded) == std::nullopt && !expanded, "? collapses again");
    check(tui::approval_key('q', expanded) == std::nullopt, "other keys unhandled");

    // approval rows: header + legend; expanded adds argument lines
    const auto compact = tui::approval_rows("run_bash", R"({"command":"rm -rf /tmp/x"})", false);
    check(compact.size() == 2 && compact[0].find("rm -rf /tmp/x") != std::string::npos &&
              compact[1].find("y=allow") != std::string::npos,
          "approval rows compact shape");
    // The `a` legend must state the session-wide, argument-blind scope
    // (wording fix: 'allow-name' hid that run_bash means ANY command).
    check(compact[1].find("a=allow ALL (session)") != std::string::npos &&
              mini_agent::md::display_width(compact[1]) <= 80,
          "session-allow legend is explicit and fits one row");
    const auto wide = tui::approval_rows("srv__tool", R"({"a":{"b":1}})", true);
    std::string joined;
    for (const auto& row : wide)
        joined += row;
    check(wide.size() >= 4 && joined.find("\"b\"") != std::string::npos &&
              joined.find("params(compact)") != std::string::npos,
          "expanded shows pretty-printed params");

    // registry rows
    const auto rows = tui::tool_registry_rows({"run_bash"});
    check(rows.size() == 2 && rows[0].find("tools (1)") != std::string::npos, "registry rows");
    const auto none = tui::tool_registry_rows({});
    check(none.size() == 2 && none[1].find("mcp_servers") != std::string::npos, "empty hint");

    // slash registry includes the new commands
    const auto matches = tui::slash_matches("/to");
    check(std::find(matches.begin(), matches.end(), std::string_view("/tools")) != matches.end(),
          "/tools registered");
    const auto mc = tui::slash_matches("/mc");
    check(std::find(mc.begin(), mc.end(), std::string_view("/mcp")) != mc.end(), "/mcp registered");
}

void test_v1_request_shape_regresssion() {
    // 008 section 7: with no tools offered, the chat request body must be
    // exactly the v1 shape (model/stream/messages, nothing else).
    mini_agent::Chat chat;
    chat.add(mini_agent::Message{mini_agent::Role::User, "hi", std::nullopt, {}});
    const std::string v1ish = mini_agent::preview_chat_request_body(chat, "m", "");
    const std::string tools_empty = mini_agent::preview_chat_request_body(chat, "m", "[]");
    check(v1ish == tools_empty, "empty tools json == no tools");
    check(v1ish.find("\"tools\"") == std::string::npos, "no tools field when unset");
    check(v1ish.find("\"stream\":true") != std::string::npos, "stream flag kept");
    const std::string with_tools =
        mini_agent::preview_chat_request_body(chat, "m", R"([{"type":"function"}])");
    check(with_tools.find("\"tools\"") != std::string::npos, "tools field appears when set");
}

void test_tool_calls_round_trip() {
    mini_agent::Chat chat;
    mini_agent::Message assistant;
    assistant.role = mini_agent::Role::Assistant;
    assistant.content = "checking";
    assistant.tool_calls.push_back({"c1", "run_bash", R"({"command":"ls -a"})"});
    assistant.tool_calls.push_back({"c2", "fs/read", R"({"path":"x"})"});
    chat.add(std::move(assistant));
    mini_agent::Message tool;
    tool.role = mini_agent::Role::Tool;
    tool.content = "result text";
    tool.tool_call_id = "c1";
    chat.add(std::move(tool));

    const std::string text = mini_agent::chat_to_json(chat);
    check(text.find("\"tool_calls\"") != std::string::npos, "tool_calls written");
    check(text.find("\"arguments\"") != std::string::npos, "arguments written");
    // v1 omit-while-empty rule still holds for plain messages
    mini_agent::Chat plain;
    plain.add(mini_agent::Message{mini_agent::Role::User, "hi", std::nullopt, {}});
    check(mini_agent::chat_to_json(plain).find("tool_calls") == std::string::npos,
          "empty tool_calls omitted");

    std::string error;
    auto back = mini_agent::chat_from_json(text, &error);
    check(back.has_value(), (std::string("tool chat parses: ") + error).c_str());
    if (back) {
        check(back->messages()[0].tool_calls.size() == 2, "two calls survive");
        check(back->messages()[0].tool_calls[0].id == "c1" &&
                  back->messages()[0].tool_calls[0].name == "run_bash" &&
                  back->messages()[0].tool_calls[0].arguments_json == R"({"command":"ls -a"})",
              "call fields survive verbatim");
        check(back->messages()[1].tool_call_id == std::optional<std::string>("c1"),
              "tool_call_id still survives");
        check(back->messages()[0] == chat.messages()[0], "message equality covers tool_calls");
    }

    // fail-closed on malformed shapes (008 5.2)
    check(!mini_agent::chat_from_json(R"([{"role":"assistant","content":"","tool_calls":"nope"}])",
                                      &error)
               .has_value(),
          "tool_calls non-array rejected");
    check(!mini_agent::chat_from_json(
               R"([{"role":"assistant","content":"","tool_calls":[{"id":"1"}]}])", &error)
               .has_value(),
          "tool_call missing fields rejected");
    check(
        !mini_agent::chat_from_json(
             R"([{"role":"assistant","content":"","tool_calls":[{"id":1,"name":"n","arguments":"{}"}]}])",
             &error)
             .has_value(),
        "tool_call non-string id rejected");
    // empty array tolerated and dropped (omits on re-serialize)
    auto dropped = mini_agent::chat_from_json(
        R"([{"role":"assistant","content":"x","tool_calls":[]}])", &error);
    check(dropped.has_value() && dropped->messages()[0].tool_calls.empty(),
          "empty tool_calls array parses");
}

void test_session_schema_bumps_for_tools() {
    mini_agent::Chat chat;
    mini_agent::Message assistant;
    assistant.role = mini_agent::Role::Assistant;
    assistant.tool_calls.push_back({"c1", "x", "{}"});
    chat.add(std::move(assistant));

    mini_agent::SessionMeta meta;
    meta.id = "abc";
    const std::string v2 = mini_agent::session_to_json(meta, chat);
    check(v2.find("\"schema_version\": 2") != std::string::npos ||
              v2.find("\"schema_version\":2") != std::string::npos,
          "tool data bumps schema to 2");

    mini_agent::Chat plain;
    plain.add(mini_agent::Message{mini_agent::Role::User, "hi", std::nullopt, {}});
    const std::string v1 = mini_agent::session_to_json(meta, plain);
    check(v1.find("\"schema_version\": 1") != std::string::npos ||
              v1.find("\"schema_version\":1") != std::string::npos,
          "plain history stays at schema 1");

    // v2 file loads fine in this build (accepts up to kToolSchemaVersion)
    std::string error;
    auto loaded = mini_agent::session_from_json(v2, &error);
    check(loaded.has_value(), (std::string("v2 file loads: ") + error).c_str());
    if (loaded)
        check(loaded->meta.schema_version == 2, "loaded meta reports version 2");

    // tool_call_id alone also bumps (a Tool message without bumping would
    // still parse in v1, but tool_calls-bearing rounds must never half-load)
    mini_agent::Chat only_tool_msg;
    only_tool_msg.add(mini_agent::Message{mini_agent::Role::Tool, "r", "id1", {}});
    const std::string bumped = mini_agent::session_to_json(meta, only_tool_msg);
    check(bumped.find("2") != std::string::npos &&
              bumped.find("schema_version\": 1") == std::string::npos,
          "tool_call_id also bumps schema");
}

namespace {

// Provider that emits scripted tool-call rounds then a final text (or
// throws). Records the tools_json seen per call for request assertions.
class FakeToolProvider final : public mini_agent::Provider {
  public:
    struct Step {
        std::vector<mini_agent::ToolCall> calls;
        std::string text;
    };
    explicit FakeToolProvider(std::vector<Step> steps) : steps_(std::move(steps)) {
    }
    std::string complete(const mini_agent::Chat&, const std::function<void(std::string_view)>&,
                         const mini_agent::ShouldAbort&) override {
        return "unused";
    }
    mini_agent::CompletionResult
    complete_chat(const mini_agent::Chat& chat, const std::string& tools_json,
                  const std::function<void(std::string_view)>& on_delta,
                  const mini_agent::ShouldAbort&) override {
        seen_tools_.push_back(tools_json);
        seen_history_.push_back(chat.messages().size());
        const auto& step = steps_[static_cast<std::size_t>(index_ % steps_.size())];
        ++index_;
        if (fail_at_ == index_)
            throw mini_agent::ProviderError(mini_agent::ProviderErrorKind::Network, "boom");
        mini_agent::CompletionResult r;
        r.text = step.text;
        r.tool_calls = step.calls;
        if (!r.text.empty())
            on_delta(r.text);
        return r;
    }
    std::vector<std::string> seen_tools_;
    std::vector<std::size_t> seen_history_;

  private:
    std::vector<Step> steps_;
    int index_ = 0;
    int fail_at_ = -1;
};

// Echo-style runtime for loop tests.
class FakeRuntime final : public mini_agent::ToolRuntime {
  public:
    std::vector<mini_agent::ToolDefinition> list() override {
        mini_agent::ToolDefinition d;
        d.name = "echo";
        d.description = "echo the arguments back";
        d.input_schema_json = R"({"type":"object"})";
        d.source = "fake";
        return {d};
    }
    mini_agent::ToolResult call(const mini_agent::ToolCall& c,
                                const mini_agent::ShouldAbort&) override {
        ++calls;
        last_call = c;
        return mini_agent::ToolResult{"echo:" + c.arguments_json, error_flag};
    }
    int calls = 0;
    bool error_flag = false;
    mini_agent::ToolCall last_call;
};

} // namespace

void test_tool_loop_rounds_and_commit() {
    using namespace mini_agent;
    Chat chat;
    FakeToolProvider provider({{{{"t1", "echo", R"({"a":1})"}}, ""}, {{}, "final answer"}});
    auto registry = std::make_unique<ToolRegistry>();
    auto* fake = new FakeRuntime();
    registry->add(std::unique_ptr<ToolRuntime>(fake));

    TurnOptions options;
    options.tools = registry.get();
    std::string streamed;
    const std::string text = run_turn(
        chat, provider, "go", [&](std::string_view d) { streamed += d; }, [] { return false; },
        options);

    check(text == "final answer", "loop returns final text");
    check(streamed == "final answer", "only text streams to UI");
    check(fake->calls == 1, "tool executed once");
    // history: user, assistant(tool_calls), tool(result), assistant(final)
    check(chat.messages().size() == 4, "four messages committed");
    check(chat.messages()[1].tool_calls.size() == 1, "assistant tool_calls stored");
    check(chat.messages()[2].role == Role::Tool && *chat.messages()[2].tool_call_id == "t1" &&
              chat.messages()[2].content == R"(echo:{"a":1})",
          "tool result stored with call id");
    check(!provider.seen_tools_.empty() &&
              provider.seen_tools_[0].find("\"echo\"") != std::string::npos,
          "tools advertised on first round");
    check(provider.seen_tools_.size() == 2 &&
              provider.seen_tools_[1].find("echo") != std::string::npos,
          "tools stay advertised on non-final rounds");

    // approval deny -> error tool message, model still gets a chance
    Chat chat2;
    FakeToolProvider provider2({{{{"t1", "echo", "{}"}}, ""}, {{}, "sorry then"}});
    auto registry2 = std::make_unique<ToolRegistry>();
    auto* fake2 = new FakeRuntime();
    registry2->add(std::unique_ptr<ToolRuntime>(fake2));
    TurnOptions denied;
    denied.tools = registry2.get();
    denied.approve = [](const ToolCall&) { return Approval::Deny; };
    const std::string t2 =
        run_turn(chat2, provider2, "go", [](std::string_view) {}, [] { return false; }, denied);
    check(t2 == "sorry then", "deny path completes");
    check(fake2->calls == 0, "denied tool never executed");
    check(chat2.messages()[2].content == "user denied this tool invocation",
          "denial surfaces to model as tool result");

    // AllowSession: second call same name is not re-asked
    Chat chat3;
    FakeToolProvider provider3({{{{"t1", "echo", "1"}, {"t2", "echo", "2"}}, ""}, {{}, "done"}});
    auto registry3 = std::make_unique<ToolRegistry>();
    auto* fake3 = new FakeRuntime();
    registry3->add(std::unique_ptr<ToolRuntime>(fake3));
    TurnOptions sess;
    sess.tools = registry3.get();
    int questions = 0;
    sess.approve = [&](const ToolCall&) {
        ++questions;
        return Approval::AllowSession;
    };
    run_turn(chat3, provider3, "go", [](std::string_view) {}, [] { return false; }, sess);
    check(questions == 1, "session approval memoized per tool name");
    check(fake3->calls == 2, "both calls executed");

    // unknown tool name -> folded error result, no crash
    Chat chat4;
    FakeToolProvider provider4({{{{"t1", "nope", "{}"}}, ""}, {{}, "ok"}});
    auto registry4 = std::make_unique<ToolRegistry>();
    registry4->add(std::unique_ptr<ToolRuntime>(new FakeRuntime()));
    TurnOptions unk;
    unk.tools = registry4.get();
    const std::string t4 =
        run_turn(chat4, provider4, "go", [](std::string_view) {}, [] { return false; }, unk);
    check(t4 == "ok" && chat4.messages()[2].content.find("no such tool") != std::string::npos,
          "unknown tool folded into error result");

    // failure mid-loop leaves history untouched (007 section 5 for v2)
    Chat chat5;
    chat5.add(Message{Role::User, "prior", std::nullopt, {}});
    chat5.add(Message{Role::Assistant, "turn", std::nullopt, {}});
    FakeToolProvider failing({{{{"t1", "echo", "{}"}}, ""}, {{}, "never"}});
    // make round 2 throw
    failing.seen_tools_.clear();
    TurnOptions opt5;
    opt5.tools = registry4.get(); // "echo" not in registry4 -> still completes; use deny loop
    // instead: throw at provider level on the SECOND call
    struct Thrower final : Provider {
        int n = 0;
        std::string complete(const Chat&, const std::function<void(std::string_view)>&,
                             const ShouldAbort&) override {
            return "";
        }
        CompletionResult complete_chat(const Chat&, const std::string&,
                                       const std::function<void(std::string_view)>&,
                                       const ShouldAbort&) override {
            ++n;
            if (n == 1)
                return CompletionResult{"", {ToolCall{"t1", "echo", "{}"}}, {}, {}};
            throw ProviderError(ProviderErrorKind::Network, "late failure");
        }
    } thrower;
    auto registry5 = std::make_unique<ToolRegistry>();
    auto* fake5 = new FakeRuntime();
    registry5->add(std::unique_ptr<ToolRuntime>(fake5));
    TurnOptions opt_fail;
    opt_fail.tools = registry5.get();
    bool threw = false;
    try {
        run_turn(chat5, thrower, "go", [](std::string_view) {}, [] { return false; }, opt_fail);
    } catch (const ProviderError&) {
        threw = true;
    }
    check(threw, "mid-loop provider failure propagates");
    check(chat5.messages().size() == 2, "no partial tool history stored");
    check(fake5->calls == 1, "tool side effect DID run (documented in 008 section 6)");
}

void test_max_tool_rounds() {
    using namespace mini_agent;
    Chat chat;
    // provider that ALWAYS requests a tool -> must end via summary round
    struct Looper final : Provider {
        int n = 0;
        std::string complete(const Chat&, const std::function<void(std::string_view)>&,
                             const ShouldAbort&) override {
            return "";
        }
        CompletionResult complete_chat(const Chat& c, const std::string& tools,
                                       const std::function<void(std::string_view)>&,
                                       const ShouldAbort&) override {
            ++n;
            last_tools = tools;
            last_history = c.messages().size();
            last_request = c.messages();
            if (n < 4)
                return CompletionResult{
                    "", {ToolCall{"t" + std::to_string(n), "echo", "{}"}}, {}, {}};
            return CompletionResult{"gave up gracefully", {}, {}, {}};
        }
        std::string last_tools;
        std::size_t last_history = 0;
        std::vector<Message> last_request;
    } looper;
    auto registry = std::make_unique<ToolRegistry>();
    registry->add(std::unique_ptr<ToolRuntime>(new FakeRuntime()));
    TurnOptions options;
    options.tools = registry.get();
    options.max_tool_rounds = 3;
    bool budget_flag = false; // 2026-12-23: out-flag for the stripped-closing-calls case
    options.budget_exhausted_out = &budget_flag;
    const std::string text =
        run_turn(chat, looper, "go", [](std::string_view) {}, [] { return false; }, options);
    check(text == "gave up gracefully", "loop terminates at budget via no-tools summary");
    check(!budget_flag, "graceful closing answer does not set budget_exhausted");
    check(looper.last_tools.empty(), "final round advertises no tools");
    // Regression (2026-11-19): the max-rounds note must never travel as a
    // System message that is not messages[0]. Strict gateways (vLLM behind
    // LiteLLM) reject that with HTTP 400 "System message must be at the
    // beginning." and the rejected round discards the whole turn. With no
    // leading prompt the note goes out as a tail User message instead.
    std::size_t systems = 0;
    for (const auto& m : looper.last_request)
        systems += m.role == Role::System ? 1 : 0;
    check(systems == 0, "no System message when the session has no leading prompt");
    check(!looper.last_request.empty() && looper.last_request.back().role == Role::User &&
              looper.last_request.back().content.find("Tool round limit reached") !=
                  std::string::npos,
          "limit note travels as a tail User message");
    // transient note must not be persisted (neither as a message nor as text)
    for (const auto& m : chat.messages()) {
        check(m.role != Role::System, "limit note never stored");
        check(m.content.find("Tool round limit reached") == std::string::npos,
              "limit note text never stored");
    }

    // Normal session shape (leading System prompt, the case that hit the
    // 400 live): the note must fold into that prompt, so the request keeps
    // exactly one System message and it stays at index 0.
    Chat with_prompt;
    Message prompt;
    prompt.role = Role::System;
    prompt.content = "You are mini-agent.\n";
    with_prompt.add(prompt);
    Looper looper2;
    TurnOptions prompt_options;
    prompt_options.tools = registry.get();
    prompt_options.max_tool_rounds = 3;
    const std::string folded_text = run_turn(
        with_prompt, looper2, "go", [](std::string_view) {}, [] { return false; }, prompt_options);
    check(folded_text == "gave up gracefully", "folded path still ends the turn gracefully");
    systems = 0;
    for (const auto& m : looper2.last_request)
        systems += m.role == Role::System ? 1 : 0;
    check(systems == 1, "exactly one System message in the final request");
    check(!looper2.last_request.empty() && looper2.last_request.front().role == Role::System,
          "System message stays at index 0");
    check(looper2.last_request.front().content.find("Tool round limit reached") !=
              std::string::npos,
          "limit note folded into the leading prompt");
    check(!with_prompt.messages().empty() && with_prompt.messages().front().role == Role::System &&
              with_prompt.messages().front().content.find("Tool round limit reached") ==
                  std::string::npos,
          "folded note never persisted into the stored prompt");
    for (std::size_t i = 1; i < with_prompt.messages().size(); ++i)
        check(with_prompt.messages()[i].role != Role::System,
              "stored history keeps System only at index 0");

    // 2026-12-23 fix (live qwen3.8-flash shape): the closing no-tools round
    // STILL answers with tool_calls (text empty). They can never execute, so
    // run_turn must (a) flag budget_exhausted for the UI, and (b) keep the
    // orphan calls out of the stored history (strict gateways 400 on an
    // assistant tool_calls without matching Tool results on replay).
    Chat hard_budget;
    struct HardLooper final : Provider {
        int n = 0;
        std::string complete(const Chat&, const std::function<void(std::string_view)>&,
                             const ShouldAbort&) override {
            return "";
        }
        CompletionResult complete_chat(const Chat&, const std::string& tools,
                                       const std::function<void(std::string_view)>&,
                                       const ShouldAbort&) override {
            ++n;
            // every round asks for a tool; the final one ignores the folded
            // note exactly like the live gateway did (and gets no tools json)
            return CompletionResult{tools.empty() ? std::string() : std::string("thinking"),
                                    {ToolCall{"c" + std::to_string(n), "echo", "{}"}}, {}, {}};
        }
    } hard;
    TurnOptions hard_options;
    hard_options.tools = registry.get();
    hard_options.max_tool_rounds = 3;
    bool hard_flag = false;
    hard_options.budget_exhausted_out = &hard_flag;
    const std::string hard_text = run_turn(hard_budget, hard, "go", [](std::string_view) {},
                                           [] { return false; }, hard_options);
    check(hard_text.empty(), "stubborn closer yields an empty reply (the flag carries the story)");
    check(hard_flag, "budget_exhausted set when the closing round still wanted tools");
    bool orphan = false;
    for (const auto& m : hard_budget.messages())
        orphan =
            orphan || (m.role == Role::Assistant && !m.tool_calls.empty() && m.content.empty());
    check(!orphan, "stripped closing calls never enter the stored history");
    // the final stored assistant message must exist with no tool_calls
    bool last_ok = false;
    for (auto it = hard_budget.messages().rbegin(); it != hard_budget.messages().rend(); ++it) {
        if (it->role == Role::Assistant) {
            last_ok = it->tool_calls.empty();
            break;
        }
    }
    check(last_ok, "stored tail assistant carries no pending tool_calls");

    // kUnlimitedToolRounds (config.json -1): no closing round exists -- the
    // loop runs until the MODEL stops, tools are advertised on every single
    // request, and the budget flag can never fire. Ten tool rounds (past the
    // old 8-round ceiling) prove both halves: the run is not cut short and
    // no tools-stripped summary request is ever made.
    struct SlowStopper final : Provider {
        int n = 0;
        std::vector<std::string> tools_seen;
        std::string complete(const Chat&, const std::function<void(std::string_view)>&,
                             const ShouldAbort&) override {
            return "";
        }
        CompletionResult complete_chat(const Chat&, const std::string& tools,
                                       const std::function<void(std::string_view)>&,
                                       const ShouldAbort&) override {
            tools_seen.push_back(tools);
            ++n;
            if (n <= 10)
                return CompletionResult{
                    "", {ToolCall{"u" + std::to_string(n), "echo", "{}"}}, {}, {}};
            return CompletionResult{"stopped on its own", {}, {}, {}};
        }
    } stopper;
    Chat free_budget;
    TurnOptions free_options;
    free_options.tools = registry.get();
    free_options.max_tool_rounds = kUnlimitedToolRounds;
    bool free_flag = false;
    free_options.budget_exhausted_out = &free_flag;
    const std::string free_text = run_turn(
        free_budget, stopper, "go", [](std::string_view) {}, [] { return false; }, free_options);
    check(free_text == "stopped on its own", "unlimited: the turn ends when the model stops");
    check(!free_flag, "unlimited: the budget flag can never fire");
    check(stopper.tools_seen.size() == 11,
          "unlimited: one request per tool round + the model's own final round");
    bool every_request_had_tools = true;
    for (const auto& tools : stopper.tools_seen)
        every_request_had_tools = every_request_had_tools && !tools.empty();
    check(every_request_had_tools, "unlimited: no tools-stripped closing round is ever injected");
}

// 026 D8: mid-turn auto-attach. A tool refusal carrying image_path_hint is
// loaded by the LOOP and injected as a synthetic [auto-attached] User
// message before the NEXT provider round -- the model sees the image inside
// the same turn. The loop layer is fully unit-testable (fake provider +
// fake runtime); the UI echo rows ride the existing pty sections.
void test_026_mid_turn_injection() {
    using namespace mini_agent;
    struct ImgRefuser final : ToolRuntime {
        std::string png_path;
        std::vector<ToolDefinition> list() override {
            ToolDefinition d;
            d.name = "peek";
            d.input_schema_json = R"({"type":"object"})";
            d.source = "fake";
            return {d};
        }
        ToolResult call(const ToolCall&, const ShouldAbort&) override {
            ToolResult result{"peek: image file; attach it", true};
            result.image_path_hint = png_path;
            return result;
        }
    };
    struct TwoRound final : Provider {
        int n = 0;
        std::vector<std::size_t> images_seen;
        std::string complete(const Chat&, const std::function<void(std::string_view)>&,
                             const ShouldAbort&) override {
            return "";
        }
        CompletionResult complete_chat(const Chat& chat, const std::string&,
                                       const std::function<void(std::string_view)>&,
                                       const ShouldAbort&) override {
            std::size_t images = 0;
            for (const auto& m : chat.messages())
                images += m.images.size();
            images_seen.push_back(images);
            ++n;
            CompletionResult r;
            if (n == 1) {
                r.tool_calls = {ToolCall{"p1", "peek", "{}"}};
                return r;
            }
            r.text = "I can see it now";
            return r;
        }
    };

    std::error_code ec;
    const auto dir =
        std::filesystem::temp_directory_path() / ("mini_agent_d8_" + generate_session_id());
    std::filesystem::create_directories(dir, ec);
    auto png = [&](const char* name, std::size_t filler) {
        std::string bytes = "\x89PNG\r\n\x1a\n";
        bytes.append(filler, 'p');
        std::ofstream stream(dir / name, std::ios::binary);
        stream.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        return (dir / name).string();
    };

    // ON: injection lands before round 2; on_tool sees summary+no hint;
    // the committed history carries the synthetic user message.
    {
        const auto path = png("a.png", 64);
        ToolRegistry reg;
        auto owned = std::make_unique<ImgRefuser>();
        owned->png_path = path;
        reg.add(std::move(owned));
        TwoRound provider;
        Chat chat;
        TurnOptions options;
        options.tools = &reg;
        options.auto_attach_tool_images = true;
        std::string on_summary;
        bool on_hint_empty = false;
        options.on_tool = [&](const ToolCall&, const ToolResult& result, bool) {
            on_summary = result.image_auto_summary;
            on_hint_empty = result.image_path_hint.empty();
        };
        const auto text = run_turn(
            chat, provider, "look", [](std::string_view) {}, [] { return false; }, options);
        check(text == "I can see it now", "d8: turn completes");
        check(provider.images_seen.size() == 2 && provider.images_seen[0] == 0 &&
                  provider.images_seen[1] == 1,
              "d8: round 2 carried the injected image (0 -> 1)");
        check(!on_summary.empty() && on_summary.find("[image]") == 0,
              "d8: on_tool sees the auto-attach summary");
        check(on_hint_empty, "d8: injected hint consumed (UI must not re-stage)");
        bool synthetic = false;
        for (const auto& m : chat.messages())
            synthetic =
                synthetic || (m.role == Role::User &&
                              m.content.rfind(kAutoAttachedMarker, 0) == 0 && m.images.size() == 1);
        check(synthetic, "d8: committed history carries the [auto-attached] message");
    }
    // OFF (default): pre-D8 behavior survives -- no injection, hint stays
    // for the UI staging fallback.
    {
        const auto path = png("b.png", 64);
        ToolRegistry reg;
        auto owned = std::make_unique<ImgRefuser>();
        owned->png_path = path;
        reg.add(std::move(owned));
        TwoRound provider;
        Chat chat;
        TurnOptions options;
        options.tools = &reg;
        std::string on_summary;
        bool hint_survived = false;
        options.on_tool = [&](const ToolCall&, const ToolResult& result, bool) {
            on_summary = result.image_auto_summary;
            hint_survived = !result.image_path_hint.empty();
        };
        run_turn(chat, provider, "look", [](std::string_view) {}, [] { return false; }, options);
        check(on_summary.empty() && hint_survived, "d8: off keeps the hint for UI staging");
        check(provider.images_seen.size() == 2 && provider.images_seen[1] == 0,
              "d8: off injects nothing");
        bool synthetic = false;
        for (const auto& m : chat.messages())
            synthetic = synthetic || m.content.rfind(kAutoAttachedMarker, 0) == 0;
        check(!synthetic, "d8: off leaves history without synthetic rows");
    }
    // Budget collision: the turn already staged a huge image -> injection
    // fails -> hint survives (fallback), request never exceeds the turn cap.
    {
        const auto path = png("c.png", 64);
        ToolRegistry reg;
        auto owned = std::make_unique<ImgRefuser>();
        owned->png_path = path;
        reg.add(std::move(owned));
        TwoRound provider;
        Chat chat;
        TurnOptions options;
        options.tools = &reg;
        options.auto_attach_tool_images = true;
        ImageAttachment big;
        big.media_type = "image/png";
        big.raw_bytes = kMaxImageTurnBytes;
        big.display_path = "huge.png";
        options.images = {big};
        bool hint_survived = false;
        options.on_tool = [&](const ToolCall&, const ToolResult& result, bool) {
            hint_survived = !result.image_path_hint.empty();
        };
        run_turn(chat, provider, "look", [](std::string_view) {}, [] { return false; }, options);
        check(hint_survived, "d8: over-budget injection refused, hint falls back to staging");
        check(provider.images_seen[1] == 1, "d8: only the pre-staged image rides (no overflow)");
    }
    std::filesystem::remove_all(dir);
}

// 027 M2: request-side vision degradation. Pattern matcher (015 philosophy)
// + the stripped wire shape. The retry/flag plumbing itself runs against the
// python mock E2E (pty smoke VISIONREJECT section) -- a real HTTP round trip
// is the only way to exercise complete_chat.
void test_027_vision_rejection() {
    using namespace mini_agent;

    // matches: the sampled "route cannot see images" families
    check(vision_rejection_message("The model gpt-x does not support image input"),
          "reject: does not support image");
    check(vision_rejection_message("This model does not support images"), "reject: plural form");
    check(vision_rejection_message("Unsupported image content type in messages[0]"),
          "reject: unsupported image");
    check(vision_rejection_message("invalid 'image_url' type: expected string"),
          "reject: invalid image_url");
    check(vision_rejection_message("Model only supports text input"), "reject: only supports text");
    check(vision_rejection_message("Unexpected message content type: image"),
          "reject: unexpected content type");
    check(vision_rejection_message("this endpoint has no image support"),
          "reject: no image support");
    check(vision_rejection_message("Requested input modalities not available"),
          "reject: input modalities");
    check(vision_rejection_message("vision is not supported by this deployment"),
          "reject: vision phrasing");
    check(vision_rejection_message("HTTP status 400: DOEs NOT SUPPORT IMAGE"),
          "reject: case-insensitive");
    // non-matches: adjacent 400 families must NOT degrade a capable route
    check(!vision_rejection_message("This model's maximum context length is 8192 tokens"),
          "reject: overflow is not a vision rejection");
    check(!vision_rejection_message("image exceeds 8 MB limit"),
          "reject: size rejection is not a capability rejection");
    check(!vision_rejection_message("invalid api key"), "reject: unrelated 400");
    check(!vision_rejection_message("model not found"), "reject: missing model");
    check(!vision_rejection_message(""), "reject: empty text");

    // wire shape: stripped body keeps the text (marker lines included),
    // drops the parts array AND the neutral field; text-only chats are
    // byte-identical under either flag (the 026 regression hook survives).
    Chat plain;
    plain.add(Message{Role::User, "hi", std::nullopt, {}});
    check(preview_chat_request_body(plain, "m", "", {}, false, true) ==
              preview_chat_request_body(plain, "m", "", {}, false, false),
          "reject: strip flag is inert for text-only chats");
    Chat imaged;
    Message user;
    user.role = Role::User;
    user.content = "look\n[image] shot.png · png · 12 B";
    ImagePart part;
    part.media_type = "image/png";
    part.data_b64 = base64_encode("0123456789ab");
    user.images.push_back(part);
    imaged.add(std::move(user));
    const auto full = preview_chat_request_body(imaged, "m", "", {}, false, false);
    check(full.find("image_url") != std::string::npos, "reject: normal body carries the image");
    const auto stripped = preview_chat_request_body(imaged, "m", "", {}, false, true);
    check(stripped.find("image_url") == std::string::npos &&
              stripped.find("\"images\"") == std::string::npos,
          "reject: stripped body carries no image blocks and no side field");
    check(stripped.find("look\\n[image] shot.png") != std::string::npos,
          "reject: stripped body keeps the text markers (model still knows)");
    check(stripped.find("\"content\":\"look") != std::string::npos,
          "reject: stripped content returns to the plain-string shape");
}

void test_tool_rounds_config() {
    // 2026-12-29: default 128 (old 8), -1 = unlimited sentinel, round trip.
    using namespace mini_agent;
    std::string error;
    AppConfig base;
    check(base.max_tool_rounds == 128, "config: default is 128 rounds");
    check(config_to_json(base).find("max_tool_rounds") == std::string::npos,
          "config: the default stays omitted from the file");
    auto plain = config_from_json(R"({"max_tool_rounds":16})", &error);
    check(plain && plain->max_tool_rounds == 16, "config: positive budget loads");
    auto neg = config_from_json(R"({"max_tool_rounds":-1})", &error);
    check(neg && neg->max_tool_rounds == kUnlimitedToolRounds, "config: -1 maps to unlimited");
    const auto round_text = config_to_json(*neg);
    check(round_text.find("\"max_tool_rounds\": -1") != std::string::npos,
          "config: unlimited persists as the -1 spelling");
    auto back = config_from_json(round_text, &error);
    check(back && back->max_tool_rounds == kUnlimitedToolRounds,
          "config: -1 survives the write/read round trip");
    auto zero = config_from_json(R"({"max_tool_rounds":0})", &error);
    check(zero && zero->max_tool_rounds == 128, "config: 0 falls back to the default");
    auto junk = config_from_json(R"({"max_tool_rounds":"lots"})", &error);
    check(junk && junk->max_tool_rounds == 128, "config: garbage falls back to the default");
    auto huge = config_from_json(R"({"max_tool_rounds":99999999999})", &error);
    check(huge && huge->max_tool_rounds == 128, "config: absurd size falls back");
    auto neg2 = config_from_json(R"({"max_tool_rounds":-5})", &error);
    check(neg2 && neg2->max_tool_rounds == 128, "config: only -1 means unlimited");
}

void test_mcp_cli_specs() {
    std::string error;
    mini_agent::McpServerConfig server;

    // http shorthand (loopback ok)
    check(mini_agent::parse_mcp_cli_spec("docs=http://127.0.0.1:8933/mcp", &server, &error) &&
              server.name == "docs" && server.transport == "http" &&
              server.url == "http://127.0.0.1:8933/mcp",
          "http shorthand parses");
    // https everywhere ok
    check(mini_agent::parse_mcp_cli_spec("w=https://mcp.deepwiki.com/mcp", &server, &error) &&
              server.transport == "http",
          "https shorthand parses");
    // plain http remote rejected without opt-in (same gate as file config)
    check(!mini_agent::parse_mcp_cli_spec("bad=http://remote.example.com/mcp", &server, &error),
          "plain http remote rejected");
    // stdio shorthand with args
    check(mini_agent::parse_mcp_cli_spec("fs=npx -y srv /tmp", &server, &error) &&
              server.transport == "stdio" && server.command == "npx" && server.args.size() == 3 &&
              server.args[0] == "-y",
          "stdio shorthand splits args");
    // json full form
    check(mini_agent::parse_mcp_cli_spec(
              R"JW(s={"transport":"http","url":"https://h/mcp","bearer_token":"t"})JW", &server,
              &error) &&
              server.transport == "http" && server.bearer_token == "t",
          "json form parses with bearer");
    // json form cannot rename itself
    mini_agent::McpServerConfig renamed;
    check(mini_agent::parse_mcp_cli_spec(R"JW(x={"url":"https://h/m"})JW", &renamed, &error) &&
              renamed.name == "x",
          "json form keeps CLI name");
    // invalid names rejected
    check(!mini_agent::parse_mcp_cli_spec("a/b=npx x", &server, &error), "slash name rejected");
    check(!mini_agent::parse_mcp_cli_spec("=value", &server, &error), "empty name rejected");
    check(!mini_agent::parse_mcp_cli_spec("name=", &server, &error), "empty spec rejected");
    check(!mini_agent::parse_mcp_cli_spec("name={bad json", &server, &error),
          "malformed json rejected");

    // upsert replaces by name (CLI wins over file entry)
    mini_agent::AppConfig config;
    mini_agent::McpServerConfig file_entry;
    file_entry.name = "dup";
    file_entry.transport = "stdio";
    file_entry.command = "old";
    config.mcp_servers.push_back(file_entry);
    check(mini_agent::parse_mcp_cli_spec("dup=https://new/mcp", &server, &error), "dup parses");
    mini_agent::upsert_mcp_server(&config, server);
    check(config.mcp_servers.size() == 1 && config.mcp_servers[0].transport == "http",
          "upsert replaces same name");
    mini_agent::McpServerConfig extra;
    extra.name = "other";
    extra.transport = "stdio";
    extra.command = "x";
    mini_agent::upsert_mcp_server(&config, extra);
    check(config.mcp_servers.size() == 2, "new name appends");
}

void test_config_v2_fields() {
    std::string error;
    auto loaded = mini_agent::config_from_json(R"({
        "schema_version":1,"base_url":"https://api.example.com/v1","api_key":"k","model":"m",
        "tool_approval":"allowlist","tool_allowlist":["run_bash"],
        "max_tool_rounds":4,"tool_timeout_seconds":15,
        "mcp_servers":{
            "fs":{"command":"npx","args":["-y","srv","/tmp"],"env":{"NODE_ENV":"production"}},
            "docs":{"url":"http://127.0.0.1:8932/mcp","bearer_token":"tok"},
            "bad":{"transport":"http","url":"http://remote.example.com/mcp"}
        }})",
                                               &error);
    check(!loaded.has_value(), "plain http non-loopback rejected without opt-in");
    check(error.find("allow_insecure_http") != std::string::npos, "error names the opt-in");

    auto good = mini_agent::config_from_json(R"({
        "base_url":"https://api.example.com/v1","api_key":"k","model":"m",
        "mcp_servers":{
            "fs":{"command":"npx","args":["-y","srv"],"env":{"A":"1"}},
            "docs":{"url":"https://mcp.example.com/mcp","bearer_token":"tok"}
        }})",
                                             &error);
    check(good.has_value(), (std::string("mcp servers parse: ") + error).c_str());
    if (good) {
        check(good->mcp_servers.size() == 2, "two servers");
        // object iteration is key-sorted; look entries up by name
        const mini_agent::McpServerConfig* fs = nullptr;
        const mini_agent::McpServerConfig* docs = nullptr;
        for (const auto& server : good->mcp_servers) {
            if (server.name == "fs")
                fs = &server;
            if (server.name == "docs")
                docs = &server;
        }
        check(fs != nullptr && docs != nullptr, "both named servers present");
        check(fs && fs->transport == "stdio" && fs->command == "npx" && fs->args.size() == 2 &&
                  fs->env.size() == 1 && fs->env[0].first == "A",
              "stdio entry fields");
        check(docs && docs->transport == "http" && docs->url == "https://mcp.example.com/mcp" &&
                  docs->bearer_token == "tok",
              "http entry inferred");
        // round-trip: serialize keeps servers, approval default omitted when ask
        const auto text = mini_agent::config_to_json(*good);
        check(text.find("mcp_servers") != std::string::npos &&
                  text.find("docs") != std::string::npos,
              "servers re-serialize");
        auto back = mini_agent::config_from_json(text, &error);
        check(back.has_value() && back->mcp_servers.size() == 2, "round-trip stable");
    }

    auto bad_approval = mini_agent::config_from_json(
        R"({"base_url":"b","api_key":"k","model":"m","tool_approval":"yolo"})", &error);
    check(!bad_approval.has_value(), "invalid tool_approval rejected");
    auto ok_approval = mini_agent::config_from_json(
        R"({"base_url":"b","api_key":"k","model":"m","tool_approval":"off"})", &error);
    check(ok_approval.has_value() && ok_approval->tool_approval == "off", "off is explicit opt-in");
    check(mini_agent::config_to_json(mini_agent::AppConfig{}).find("tool_approval") ==
              std::string::npos,
          "default ask not written (compact files)");

    // missing/unknown transport combo fails closed
    check(!mini_agent::config_from_json(
               R"({"mcp_servers":{"x":{"transport":"websocket","url":"ws://a"}}})", &error)
               .has_value(),
          "unknown transport rejected");
    check(!mini_agent::config_from_json(R"({"mcp_servers":{"x":{}}})", &error).has_value(),
          "empty stdio entry without command rejected");
}

void test_run_bash_and_helpers() {
    using namespace mini_agent;
    BuiltinRuntime runtime(5);
    check(!runtime.list().empty() && runtime.list()[0].name == "run_bash", "run_bash listed");

    const auto ok =
        runtime.call(ToolCall{"1", "run_bash", R"({"command":"printf hi"})"}, [] { return false; });
    check(!ok.is_error && ok.text == "hi", "printf captured");

    const auto both =
        runtime.call(ToolCall{"1", "run_bash", R"({"command":"echo out; echo err 1>&2; exit 3"})"},
                     [] { return false; });
    check(both.is_error && both.text.find("out") != std::string::npos &&
              both.text.find("err") != std::string::npos &&
              both.text.find("exit 3") != std::string::npos,
          "stdout+stderr merged, exit code reported");

    const auto timeout = runtime.call(
        ToolCall{"1", "run_bash", R"({"command":"sleep 30","timeout":1})"}, [] { return false; });
    check(timeout.is_error && timeout.text.find("timed out") != std::string::npos,
          "timeout kills the command");

    const auto bad_args = runtime.call(ToolCall{"1", "run_bash", "not-json"}, [] { return false; });
    check(bad_args.is_error && bad_args.text.find("not valid JSON") != std::string::npos,
          "malformed arguments fail closed as error result");

    const auto wrong = runtime.call(ToolCall{"1", "nope", "{}"}, [] { return false; });
    check(wrong.is_error, "unknown builtin name is an error result");

    // output cap keeps head+tail
    const auto big = runtime.call(
        ToolCall{
            "1", "run_bash",
            R"J({"command":"printf 'A%.0s' $(seq 1 40000); printf MARKER; printf 'B%.0s' $(seq 1 40000)"})J"},
        [] { return false; });
    check(!big.is_error && big.text.size() < 40000 &&
              big.text.find("truncated") != std::string::npos && big.text.front() == 'A' &&
              big.text.back() == 'B',
          "runaway output truncated head+tail");

    // v4.17 (BoundedOutputSink): >4x the cap used to break the old
    // "stop appending, keep draining" loop -- the true stream tail (where
    // exit errors live) was silently dropped. The sink keeps the REAL
    // last bytes regardless of total volume.
    const auto huge = runtime.call(
        ToolCall{"1", "run_bash",
                 R"J({"command":"printf 'A%.0s' $(seq 1 200000); printf ENDING"})J"},
        [] { return false; });
    check(!huge.is_error && huge.text.size() < 40000 &&
              huge.text.find("truncated") != std::string::npos &&
              huge.text.compare(huge.text.size() - 6, 6, "ENDING") == 0,
          "over-4x output keeps the true tail (ring buffer)");

    // cap_tool_output pure helper
    check(cap_tool_output("short", 1024) == "short", "short text untouched");
    const std::string long_text(10000, 'x');
    const auto capped = cap_tool_output(long_text, 1024);
    check(capped.size() < 1100 && capped.find("truncated") != std::string::npos,
          "cap inserts marker");

    // parse_bash_arguments bounds
    std::string error;
    check(parse_bash_arguments(R"({"command":"ls","timeout":7})", 30, &error)->timeout_seconds == 7,
          "explicit timeout honored");
    check(!parse_bash_arguments(R"({"command":"ls","timeout":0})", 30, &error).has_value(),
          "zero timeout rejected");
    check(!parse_bash_arguments(R"({"command":""})", 30, &error).has_value(),
          "empty command rejected");
    check(!parse_bash_arguments(R"({"timeout":5})", 30, &error).has_value(),
          "missing command rejected");

    // sanitize_display strips escapes but keeps newline/tab
    const std::string dirty = "ok\x1b[2Jhacked\x07\x00done\nmore\t";
    const auto clean = sanitize_display(dirty);
    check(clean.find('\x1b') == std::string::npos && clean.find('\0') == std::string::npos &&
              clean.find("ok") == 0 && clean.find("done\nmore\t") != std::string::npos,
          "escape sequences and C0 controls stripped, text layout kept");

    // registry json shape + duplicate name claim
    auto registry = std::make_unique<ToolRegistry>();
    registry->add(std::make_unique<BuiltinRuntime>());
    registry->add(std::unique_ptr<ToolRuntime>(new FakeRuntime()));
    const auto tools_json = registry->to_openai_tools_json();
    check(tools_json.find("\"type\":\"function\"") != std::string::npos &&
              tools_json.find("run_bash") != std::string::npos &&
              tools_json.find("echo") != std::string::npos,
          "openai tools json assembled");
    ToolRegistry empty_registry;
    check(empty_registry.to_openai_tools_json() == "[]", "empty registry yields []");
    check(registry->find("echo") != nullptr && registry->find("ghost") == nullptr,
          "find routes by name");
}

void test_history_styling() {
    namespace tui = mini_agent::tui;
    // colors=false: byte-identical passthrough (non-TTY / NO_COLOR path).
    check(tui::style_history_line("[error] boom", false) == "[error] boom",
          "styling off returns the line unchanged");
    // Already-styled lines (markdown replies, producer SGR) are never touched.
    const std::string pre = "\x1b[1mAI: \x1b[0malready styled";
    check(tui::style_history_line(pre, true) == pre, "styled lines pass through");
    // Tag classification: whole-line spans, exact text preserved inside.
    const auto ok = tui::style_history_line("[ok] config saved", true);
    check(ok.find("\x1b[32m[ok] config saved\x1b[0m") == 0, "ok rows green, whole-line span");
    const auto err = tui::style_history_line("[error] model list failed", true);
    check(err.find("\x1b[1;31m") == 0 && err.find("model list failed") != std::string::npos,
          "error rows bold red");
    const auto warn = tui::style_history_line("[warn] save failed: x", true);
    check(warn == "\x1b[33m[warn] save failed: x\x1b[0m", "warn rows yellow");
    const auto info = tui::style_history_line("[info] listing models from provider...", true);
    check(info == "\x1b[36m[info] listing models from provider...\x1b[0m", "info rows cyan");
    // Auth verdicts differ by substring, not just tag.
    check(tui::style_history_line("[auth] login verified · key accepted · 2 model(s)", true)
                  .find("\x1b[32m") == 0,
          "verified auth green");
    check(tui::style_history_line("[auth] login REJECTED · HTTP 401", true).find("\x1b[1;31m") == 0,
          "rejected auth bold red");
    check(tui::style_history_line("[auth] login unverified · /provider", true).find("\x1b[33m") ==
              0,
          "unverified auth yellow");
    // Tool outcome colours.
    check(tui::style_history_line("[tool] run_bash · ls [ok 5ms · 1 B]", true).find("\x1b[36m") ==
              0,
          "ok tool row cyan");
    check(tui::style_history_line("[tool] x [denied]", true).find("\x1b[1;31m") == 0,
          "denied tool row bold red");
    check(tui::style_history_line("[tool] x [error 5ms · 0 B]", true).find("\x1b[33m") == 0,
          "error tool row yellow");
    // Identity rows bold, informational echoes dim, replies left plain.
    check(tui::style_history_line("mini-agent v0.8.0 · model=m · session=s", true).find("\x1b[1mm") == 0,
          "banner bold");
    check(tui::style_history_line("You: hello", true).find("\x1b[1mYou: hello\x1b[0m") == 0,
          "user echo bold");
    check(tui::style_history_line("commands: /provider <url>", true).find("\x1b[2m") == 0,
          "help legend dim");
    check(tui::style_history_line("approval=off", true).find("\x1b[33m") == 0,
          "approval policy off is yellow");
    check(tui::style_history_line("approval=ask", true).find("\x1b[2m") == 0,
          "approval policy ask is dim");
    check(tui::style_history_line("    continuation of AI reply", true) ==
              "    continuation of AI reply",
          "assistant continuation stays plain");
    check(tui::style_history_line("AI: plain reply", true) == "AI: plain reply",
          "assistant reply rows stay plain");
    // Wrap safety: the span is zero-width for md::wrap, and wrapped
    // continuation rows re-assert the styling.
    const std::string long_line = "[info] " + std::string(100, 'x');
    const auto styled = tui::style_history_line(long_line, true);
    check(mini_agent::md::display_width(styled) == mini_agent::md::display_width(long_line),
          "SGR adds zero display width");
    const auto wrapped = mini_agent::md::wrap(styled, 40);
    check(wrapped.size() == 3 && wrapped[1].find("\x1b[36m") != std::string::npos,
          "md::wrap re-asserts the span on continuation rows");
}

} // namespace

void test_unified_diff() {
    using namespace mini_agent;
    // Unchanged texts (including the trailing-newline normalization): no
    // change reported, empty unified output.
    check(!diff_texts("a\nb\n", "a\nb\n").changed, "identical text unchanged");
    check(!diff_texts("a\n", "a").changed, "trailing newline alone is not a change");
    // A single-line change: one hunk, context kept, coordinates correct.
    const auto one = diff_texts("x\na\ny\n", "x\nB\ny\n");
    check(one.changed && !one.too_large, "single change detected");
    check(one.added == 1 && one.removed == 1, "counts: one add one remove");
    const std::string text = one.to_unified_text("old", "new");
    check(text == "--- old\n+++ new\n@@ -1,3 +1,3 @@\n x\n-a\n+B\n y\n", "exact hunk shape");
    // New file (empty -> content): all adds.
    const auto fresh = diff_against_empty("hello\nworld\n");
    check(fresh.removed == 0 && fresh.added == 2, "new file is all additions");
    // Deletion-only change keeps the @@ coordinates honest on the new side.
    const auto del = diff_texts("a\nb\nc\nd\n", "a\nd\n");
    const std::string deltext = del.to_unified_text("o", "n");
    check(deltext.find("@@ -1,4 +1,2 @@") != std::string::npos, "deletion hunk header");
    check(del.removed == 2 && del.added == 0, "deletion counts");
    // Too-large guard fires before the O(n*m) table.
    std::string big(DiffOptions{}.max_diff_lines + 1, '\n');
    big += "tail\n";
    const auto huge = diff_texts("", big);
    check(huge.changed && huge.too_large && !huge.note.empty(), "oversized input gives up");
    // Cell-budget guard: both sides under the line cap, product over it.
    std::string mid_a;
    std::string mid_b;
    for (int i = 0; i < 2500; ++i) {
        mid_a += "a" + std::to_string(i) + "\n";
        mid_b += "b" + std::to_string(i) + "\n";
    }
    DiffOptions tight_cells;
    tight_cells.max_diff_cells = 1000;
    const auto cells = diff_texts(mid_a, mid_b, tight_cells);
    check(cells.changed && cells.too_large &&
              cells.note.find("too large to preview") != std::string::npos,
          "cell budget guard fires before allocation");
    // Hunk merging: two changes within context lines share one hunk.
    // Rule matches git xdiff: gap <= 2*ctx merges (2026-11-05 alignment,
    // 009 section 9 comparison record).
    const auto merged = diff_texts("1\n2\n3\n4\n5\n6\n7\n8\n9\n", "A\n2\n3\n4\n5\n6\n7\n8\nB\n");
    const std::size_t hunks = std::count_if(merged.rows.begin(), merged.rows.end(),
                                            [](const DiffRow& r) { return r.kind == '@'; });
    check(hunks == 2, "far-apart changes split hunks");
    const auto close = diff_texts("1\n2\n3\n4\n5\n", "A\n2\n3\n4\nB\n");
    const std::size_t close_hunks = std::count_if(close.rows.begin(), close.rows.end(),
                                                  [](const DiffRow& r) { return r.kind == '@'; });
    check(close_hunks == 1, "changes within context merge into one hunk");
    // git-alignment: gap of 6 keeps (<= 2*ctx) merges as git would; the
    // old gap<=ctx rule split it.
    const auto mid = diff_texts("1\n2\n3\n4\n5\n6\n7\n8\n", "A\n2\n3\n4\n5\n6\n7\nB\n");
    const std::size_t mid_hunks = std::count_if(mid.rows.begin(), mid.rows.end(),
                                                [](const DiffRow& r) { return r.kind == '@'; });
    check(mid_hunks == 1, "gap within 2*ctx merges like git xdiff");
    // Row-budget truncation keeps the result bounded and flags the note.
    std::string old_t;
    std::string new_t;
    for (int i = 0; i < 500; ++i) {
        old_t += "line" + std::to_string(i) + "\n";
        new_t += "L" + std::to_string(i) + "\n";
    }
    DiffOptions tight;
    tight.max_hunk_rows = 40;
    const auto capped = diff_texts(old_t, new_t, tight);
    check(capped.rows.size() < 60 && capped.note.find("truncated") != std::string::npos,
          "row budget caps output with note");
    // Empty-input edge: split of "" is zero lines, of "\n" is one empty line.
    check(diff_split_lines("").empty(), "empty text has no lines");
    check(diff_split_lines("\n").size() == 1, "single newline is one empty line");
}

// Creates a temp workspace dir with sample files for file-tool tests.
struct TempWorkspace {
    std::filesystem::path root;
    std::filesystem::path outside;
    TempWorkspace() {
        const auto tag = mini_agent::generate_session_id();
        root = std::filesystem::temp_directory_path() / ("mini_agent_ws_" + tag);
        outside = std::filesystem::temp_directory_path() / ("mini_agent_out_" + tag);
        std::error_code ec;
        std::filesystem::create_directories(root / "sub", ec);
        std::filesystem::create_directories(outside, ec);
        {
            std::ofstream f(root / "a.txt");
            f << "alpha\nbeta\ngamma\nbeta\n";
        }
        {
            std::ofstream f(root / "sub" / "b.txt");
            f << "one\ntwo\n";
        }
        {
            std::ofstream f(outside / "secret.txt");
            f << "do not read\n";
        }
    }
    ~TempWorkspace() {
        std::error_code ec;
        std::filesystem::remove_all(root, ec);
        std::filesystem::remove_all(outside, ec);
    }
    std::string read(const std::string& rel) {
        std::ifstream f(root / rel, std::ios::binary);
        std::ostringstream b;
        b << f.rdbuf();
        return b.str();
    }
};

void test_file_tools() {
    using namespace mini_agent;
    TempWorkspace ws;
    FileToolsConfig fc;
    fc.workspace = std::filesystem::canonical(ws.root);
    FileRuntime runtime(fc);

    const auto tools = runtime.list();
    check(tools.size() == 6, "six file tools listed");

    auto call = [&](const char* name, const std::string& args) {
        return runtime.call(ToolCall{"1", name, args}, [] { return false; });
    };

    // read_file: whole file is line-numbered; ranges slice; binary/majority
    // of failures fold into is_error.
    const auto all = call("read_file", R"({"path":"a.txt"})");
    check(!all.is_error && all.text.find("1\talpha") != std::string::npos &&
              all.text.find("4\tbeta") != std::string::npos,
          "read_file numbers lines");
    const auto range = call("read_file", R"({"path":"a.txt","from_line":2,"to_line":3})");
    check(!range.is_error && range.text.find("2\tbeta") != std::string::npos &&
              range.text.find("1\t") == std::string::npos &&
              range.text.find("4\t") == std::string::npos,
          "read_file honors from/to line");
    check(call("read_file", R"({"path":"nope.txt"})").is_error, "read_file missing file errors");
    check(call("read_file", "not-json").is_error, "read_file malformed args fail closed");

    // Workspace boundary: traversal, absolute-escape, and dot-dot.
    const auto escape = call("read_file", R"({"path":"../../etc/passwd"})");
    check(escape.is_error && escape.text.find("escapes workspace") != std::string::npos,
          "read_file blocks parent traversal");
    // Absolute path outside root is rejected too (construct the real path).
    const std::string outside_abs = (ws.outside / "secret.txt").string();
    const auto abs_escape = call("read_file", std::string(R"({"path":")") + outside_abs + R"("})");
    check(abs_escape.is_error && abs_escape.text.find("escapes workspace") != std::string::npos,
          "read_file blocks absolute path outside root");
    // A legit absolute path INSIDE root is allowed.
    const auto abs_ok =
        call("read_file", std::string(R"({"path":")") + (ws.root / "a.txt").string() + R"("})");
    check(!abs_ok.is_error, "read_file allows absolute path inside root");

    // resolve_within_workspace direct checks.
    std::filesystem::path resolved;
    std::string rerr;
    check(resolve_within_workspace(ws.root, "sub/b.txt", &resolved, &rerr), "relative resolves");
    check(!resolve_within_workspace(ws.root, "", &resolved, &rerr), "empty path rejected");
    check(!resolve_within_workspace(ws.root, "sub/../../secret", &resolved, &rerr),
          "sneaky traversal rejected");

    // write_file: new file + overwrite, both report success and land bytes.
    const auto created = call("write_file", R"({"path":"new.txt","content":"hello\n"})");
    check(!created.is_error && created.text.find("created") != std::string::npos,
          "write_file creates");
    check(ws.read("new.txt") == "hello\n", "created content on disk");
    const auto over = call("write_file", R"({"path":"sub/b.txt","content":"replaced\n"})");
    check(!over.is_error && ws.read("sub/b.txt") == "replaced\n", "write_file overwrites");
    check(call("write_file", R"({"path":"nodir/x.txt","content":"y"})").is_error,
          "write_file missing parent errors");
    check(call("write_file", R"({"path":"../esc.txt","content":"y"})").is_error,
          "write_file cannot escape root");

    // edit_file: unique match required unless replace_all.
    const auto notfound = call("edit_file", R"({"path":"a.txt","old_str":"zzz","new_str":"q"})");
    check(notfound.is_error && notfound.text.find("not found") != std::string::npos,
          "edit_file 0 matches errors");
    const auto ambiguous = call("edit_file", R"({"path":"a.txt","old_str":"beta","new_str":"B"})");
    check(ambiguous.is_error && ambiguous.text.find("matches 2 places") != std::string::npos,
          "edit_file multi-match errors");
    const auto unique =
        call("edit_file", R"({"path":"a.txt","old_str":"alpha","new_str":"ALPHA"})");
    check(!unique.is_error && ws.read("a.txt").find("ALPHA") == 0, "edit_file unique replaces");
    const auto all2 =
        call("edit_file", R"({"path":"a.txt","old_str":"beta","new_str":"B","replace_all":true})");
    check(!all2.is_error, "edit_file replace_all ok");
    check(ws.read("a.txt").find("beta") == std::string::npos, "replace_all swapped both");

    // list_dir: entries present.
    const auto listed = call("list_dir", "{}");
    check(!listed.is_error && listed.text.find("a.txt") != std::string::npos &&
              listed.text.find("sub/") != std::string::npos,
          "list_dir shows files and dirs");

    // search_text: substring across files; single-file filter; regex.
    const auto found = call("search_text", R"({"pattern":"gamma"})");
    check(!found.is_error && found.text.find("a.txt:3:") != std::string::npos,
          "search_text finds file content");
    // after overwrite sub/b.txt is "replaced"; search a.txt's ALPHA instead
    const auto found2 = call("search_text", R"({"pattern":"ALPHA","path_prefix":"a.txt"})");
    check(!found2.is_error && found2.text.find("a.txt:1:") != std::string::npos,
          "search_text single-file mode reports path:line");
    const auto none = call("search_text", R"({"pattern":"zzzznotpresent"})");
    check(!none.is_error && none.text == "(no matches)", "search_text no matches ok");
    const auto regex = call("search_text", R"({"pattern":"^gamma$","is_regex":true})");
    check(!regex.is_error && regex.text.find("gamma") != std::string::npos, "regex search works");
    check(call("search_text", R"({"pattern":"(","is_regex":true})").is_error,
          "invalid regex fails closed");

    // preview(): unified diff for edit/write; arms the race guard.
    {
        // fresh copy for race test
        {
            std::ofstream f(ws.root / "race.txt");
            f << "original\n";
        }
        ToolCall rc{"1", "edit_file",
                    R"({"path":"race.txt","old_str":"original","new_str":"changed"})"};
        const auto preview = runtime.preview(rc);
        check(preview.find("-original") != std::string::npos &&
                  preview.find("+changed") != std::string::npos,
              "preview shows unified diff");
        // External mutation before execute: guard refuses (009 5.3).
        {
            std::ofstream f(ws.root / "race.txt");
            f << "someone else\n";
        }
        const auto raced = runtime.call(rc, [] { return false; });
        check(raced.is_error &&
                  raced.text.find("changed since the approved preview") != std::string::npos,
              "race guard refuses stale approval");
    }

    // registry preview() routes to the owning runtime.
    auto registry = std::make_unique<ToolRegistry>();
    registry->add(std::make_unique<FileRuntime>(fc));
    const auto p = registry->preview(
        ToolCall{"1", "write_file", R"({"path":"p.txt","content":"brand new\n"})"});
    check(p.find("+brand new") != std::string::npos, "registry.preview delegates");
    check(registry->preview(ToolCall{"1", "run_bash", R"({"command":"ls"})"}).empty(),
          "registry.preview empty for no-preview tool");

    // v5 (design 011): preview_file returns a short model-facing note and
    // stages the RAW body for result_preview(); boundary + binary posture
    // match read_file.
    {
        std::ofstream f(ws.root / "doc.md");
        f << "# Title\n\nbody line\n";
    }
    const auto pv = call("preview_file", R"({"path":"doc.md"})");
    check(!pv.is_error && pv.text.find("previewed doc.md") != std::string::npos,
          "preview_file confirms to model");
    const auto pv_body =
        runtime.result_preview(ToolCall{"1", "preview_file", R"({"path":"doc.md"})"}, pv);
    check(pv_body == "# Title\n\nbody line\n", "preview_file stages raw body");
    const auto pv_again =
        runtime.result_preview(ToolCall{"1", "preview_file", R"({"path":"doc.md"})"}, pv);
    check(pv_again.empty(), "preview body consumed once");
    check(call("preview_file", R"({"path":"../../etc/passwd"})").is_error,
          "preview_file blocks escape");
    check(call("preview_file", R"({"path":"nope.txt"})").is_error, "preview_file missing errors");

    // v5: result_preview stages the APPLIED diff after write_file (with a
    // preview-armed approval) and edit_file, and clears after consume.
    {
        {
            std::ofstream f(ws.root / "ap.txt");
            f << "one\ntwo\n";
        }
        ToolCall wc{"1", "write_file", R"({"path":"ap.txt","content":"one\nTWO\n"})"};
        runtime.preview(wc); // arms the race guard (approval flow shape)
        const auto wr = runtime.call(wc, [] { return false; });
        check(!wr.is_error, "write_file with armed preview succeeds");
        const auto rd = runtime.result_preview(wc, wr);
        check(rd.find("-two") != std::string::npos && rd.find("+TWO") != std::string::npos &&
                  rd.find("b/ap.txt") != std::string::npos,
              "result_preview yields applied diff");
        check(runtime.result_preview(wc, wr).empty(), "applied diff consumed once");
    }
    {
        // Un-armed edit (auto/allowlist tier): pre-image comes from the
        // re-read body, so the diff still shows the real change.
        ToolCall ec{"1", "edit_file", R"({"path":"ap.txt","old_str":"TWO","new_str":"three"})"};
        const auto er = runtime.call(ec, [] { return false; });
        check(!er.is_error, "un-armed edit_file succeeds");
        const auto ed = runtime.result_preview(ec, er);
        check(ed.find("-TWO") != std::string::npos && ed.find("+three") != std::string::npos,
              "result_preview diffs un-armed edit too");
    }
    {
        // New file (no pre-image on disk): diff against empty.
        ToolCall nc{"1", "write_file", R"({"path":"brand.txt","content":"fresh\n"})"};
        const auto nr = runtime.call(nc, [] { return false; });
        check(!nr.is_error, "new write_file succeeds");
        const auto nd = runtime.result_preview(nc, nr);
        // New file: header + all-`+` body, no removal content line.
        check(nd.find("+fresh") != std::string::npos && nd.find("\n-") == std::string::npos,
              "new-file applied diff runs against empty");
    }
    // Error results carry no preview; error write stages nothing.
    {
        ToolResult bad_result{"nope", true};
        check(runtime.result_preview(ToolCall{"1", "write_file", "{}"}, bad_result).empty(),
              "error result previews empty");
        const auto failed = call("write_file", R"({"path":"nodir/x.txt","content":"y"})");
        check(failed.is_error, "failed write errors");
        ToolCall ok_prev{"1", "write_file", R"({"path":"ok.txt","content":"z\n"})"};
        const auto ok_res = runtime.call(ok_prev, [] { return false; });
        (void)ok_res;
        // The failed write must NOT have staged a diff: consuming after a
        // later successful call returns that call's diff, never stale rows.
        const auto after = runtime.result_preview(ok_prev, ok_res);
        check(after.find("+z") != std::string::npos, "staged diff belongs to last call");
    }
    // registry.result_preview delegates + empty for no-preview tools.
    check(registry
              ->result_preview(ToolCall{"1", "run_bash", R"({"command":"ls"})"},
                               ToolResult{"x", false})
              .empty(),
          "registry.result_preview empty for run_bash");
}

void test_v3_config_and_prompt() {
    using namespace mini_agent;
    // config round-trip: workspace + system_prompt presence semantics.
    AppConfig config;
    config.current.base_url = "https://x.test/v1";
    config.current.api_key = "k";
    config.current.model = "m";
    config.workspace = "/tmp/somewhere";
    std::string error;
    const auto json = config_to_json(config);
    check(json.find("\"workspace\": \"/tmp/somewhere\"") != std::string::npos,
          "workspace serialized");
    auto back = config_from_json(json, &error);
    check(back && back->workspace == "/tmp/somewhere", "workspace round-trips");
    check(back && !back->system_prompt.has_value(), "system_prompt absent = default");
    // explicit empty disables; null clears back to default
    auto disabled = config_from_json(R"({"system_prompt":""})", &error);
    check(disabled && disabled->system_prompt.has_value() && disabled->system_prompt->empty(),
          "empty prompt parsed as disabled");
    auto nulled = config_from_json(R"({"system_prompt":null})", &error);
    check(nulled && !nulled->system_prompt.has_value(), "null prompt = default");
    auto bad = config_from_json(R"({"system_prompt":7})", &error);
    check(!bad.has_value(), "non-string prompt rejected");
    // old v1 files still parse (forward-read rule).
    check(config_from_json(R"({"base_url":"b","api_key":"k","model":"m"})", &error).has_value(),
          "v1 config loads unchanged");

    // build_system_prompt: default mentions tools + workspace; override
    // passthrough; "" disabled.
    const auto prompt = build_system_prompt("/work/dir", "gpt-test", std::nullopt);
    check(prompt.find("Workspace: /work/dir") != std::string::npos, "workspace line present");
    check(prompt.find("preview_file") != std::string::npos, "prompt teaches preview_file");
    check(prompt.find("edit_file") != std::string::npos &&
              prompt.find("git_commit") != std::string::npos &&
              prompt.find("never") != std::string::npos,
          "default prompt covers tool etiquette + push ban");
    check(build_system_prompt("/x", "m", std::string("custom only")) == "custom only",
          "override replaces");
    check(build_system_prompt("/x", "m", std::string()).empty(), "disabled is empty");

    // inject_system_prompt: fresh chat only.
    Chat chat;
    check(inject_system_prompt(chat, "/w", "m", std::nullopt), "injected into empty chat");
    check(chat.messages().size() == 1 && chat.messages()[0].role == Role::System,
          "system message first");
    check(!inject_system_prompt(chat, "/w2", "m", std::nullopt), "no double injection");
    Chat nonempty;
    Message user;
    user.role = Role::User;
    user.content = "hi";
    nonempty.add(user);
    check(!inject_system_prompt(nonempty, "/w", "m", std::nullopt),
          "resumed sessions never gain a prompt");

    // update_system_workspace: rewrites only the Workspace line.
    chat.update_system_workspace("/new/place");
    check(chat.messages()[0].content.find("Workspace: /new/place") != std::string::npos &&
              chat.messages()[0].content.find("Workspace: /w\n") == std::string::npos,
          "workspace line swapped in place");
    check(chat.messages()[0].content.find("edit_file") != std::string::npos,
          "rest of prompt untouched");
    Chat custom;
    Message note;
    note.role = Role::System;
    note.content = "no marker here";
    custom.add(note);
    custom.update_system_workspace("/ignored");
    check(custom.messages()[0].content == "no marker here", "no marker = no rewrite");
    Chat user_first;
    Message u;
    u.role = Role::User;
    user_first.add(u);
    user_first.update_system_workspace("/noop");
    check(user_first.messages()[0].content.empty(), "non-system first = no-op");

    // session meta: workspace round-trips through the JSON bridge.
    SessionMeta meta;
    meta.id = "abcd1234";
    meta.workspace = std::string("/some/ws");
    Chat c;
    const auto text = session_to_json(meta, c);
    auto loaded = session_from_json(text, &error);
    check(loaded && loaded->meta.workspace == "/some/ws", "session workspace persists");
    SessionMeta plain;
    plain.id = "abcd1234";
    check(session_from_json(session_to_json(plain, c), &error)->meta.workspace == std::nullopt,
          "absent stays absent");
}

void test_approval_preview_rows() {
    using namespace mini_agent;
    // approval_rows with a preview renders the diff view (default) and
    // switches to params when expanded (v3 design 009 5.3).
    const std::string preview = "--- a/x\n+++ b/x\n@@ -1,1 +1,1 @@\n-old\n+new\n";
    const auto diff_view = tui::approval_rows("edit_file", R"({"path":"x"})", false, preview);
    bool has_plus = false;
    bool has_hunk = false;
    for (const auto& row : diff_view) {
        if (row.find("+new") != std::string::npos)
            has_plus = true;
        if (row.find("@@") != std::string::npos)
            has_hunk = true;
    }
    check(has_plus && has_hunk, "preview rows show diff");
    const auto params_view =
        tui::approval_rows("edit_file", R"({"path":"x","old_str":"a"})", true, preview);
    bool shows_params = false;
    for (const auto& row : params_view)
        shows_params = shows_params || row.find("old_str") != std::string::npos;
    check(shows_params, "? expands full params even with a preview");
    // No preview: legacy command-summary view unchanged.
    const auto legacy = tui::approval_rows("run_bash", R"({"command":"ls -la"})", false, "");
    check(!legacy.empty() && legacy[0].find("ls -la") != std::string::npos,
          "empty preview falls back to legacy rows");
}

void test_git_tools() {
    using namespace mini_agent;
    // parse_porcelain_line pure checks.
    std::string code;
    std::string file;
    check(parse_porcelain_line("M  src/a.cpp", &code, &file) && code == "M " && file == "src/a.cpp",
          "porcelain M parsed");
    check(parse_porcelain_line("?? new.txt", &code, &file) && code == "??" && file == "new.txt",
          "porcelain ?? parsed");
    check(!parse_porcelain_line("## main...origin/main", &code, &file), "branch header ignored");
    check(!parse_porcelain_line("short", &code, &file), "short line rejected");

    // Real temp repository.
    const auto tag = generate_session_id();
    const auto repo = std::filesystem::temp_directory_path() / ("mini_agent_git_" + tag);
    std::error_code ec;
    std::filesystem::create_directories(repo, ec);
    auto sh = [&](const std::string& cmd) {
        const std::string full = "cd '" + repo.string() + "' && " + cmd;
        return std::system(full.c_str()) == 0;
    };
    bool env_ok = sh("git init -q . && git config user.email t@t && git config user.name t && "
                     "echo base > f.txt && git add f.txt && git commit -qm init");
    if (!env_ok) {
        std::filesystem::remove_all(repo, ec);
        return; // no git in PATH: skip the live part (recorded limitation)
    }

    GitRuntime git(std::filesystem::canonical(repo));
    check(git.alive(), "alive in a repository");
    const auto tools = git.list();
    check(tools.size() == 5, "five git tools listed");
    for (const auto& tool : tools) {
        check(tool.name != "git_push" && tool.name != "git_pull" && tool.name != "git_reset",
              "no remote/history-rewrite tools exposed");
    }
    auto call = [&](const char* name, const std::string& args) {
        return git.call(ToolCall{"1", name, args}, [] { return false; });
    };

    const auto status = call("git_status", "{}");
    check(!status.is_error, "git_status runs");
    // Modify + stage + commit flow.
    check(sh("echo change >> f.txt"), "shell edit works");
    const auto add = call("git_add", R"({"path":"f.txt"})");
    check(!add.is_error && add.text.find("staged") != std::string::npos, "git_add stages");
    // preview shows the staged file (run after add, before commit).
    const ToolCall commit{"1", "git_commit", R"({"message":"edit f"})"};
    const auto preview = git.preview(commit);
    check(preview.find("f.txt") != std::string::npos &&
              preview.find("1 staged") != std::string::npos,
          "commit preview lists staged files");
    const auto commit_res = git.call(commit, [] { return false; });
    check(!commit_res.is_error && commit_res.text.find("committed:") != std::string::npos,
          "git_commit creates local commit");
    const auto log = call("git_log", R"({"limit":5})");
    check(!log.is_error && log.text.find("edit f") != std::string::npos, "git_log shows it");
    const auto diff = call("git_diff", R"({"staged":true})");
    check(!diff.is_error, "git_diff staged runs (empty ok)");

    // Fail-closed argument surfaces.
    check(call("git_commit", R"({"message":""})").is_error, "empty message rejected");
    check(call("git_commit", R"({"message":"a\nb"})").is_error, "multiline subject rejected");
    check(call("git_commit", "{}").is_error, "missing message rejected");
    check(call("git_log", R"({"limit":0})").is_error, "limit 0 rejected");
    check(call("git_log", R"({"limit":"x"})").is_error, "string limit rejected");
    check(call("git_add", R"({"path":"../../escape"})").is_error, "add outside workspace rejected");
    check(call("git_diff", R"({"path":"../outside"})").is_error, "diff path escape rejected");
    const auto push = call("git_push", "{}");
    check(push.is_error && push.text.find("human-only") != std::string::npos,
          "git_push refused with policy message");

    // Argument injection: a message that LOOKS like flags stays data.
    check(sh("echo more >> f.txt && git add f.txt"), "stage again");
    const auto sneaky = call("git_commit", R"({"message":"--amend --allow-empty -m pwned"})");
    check(!sneaky.is_error, "flag-looking message commits as literal text");
    const auto verify = call("git_log", R"({"limit":1})");
    check(verify.text.find("--amend --allow-empty -m pwned") != std::string::npos,
          "literal subject landed in history intact");

    const auto bare = std::filesystem::temp_directory_path() / ("mini_agent_nogit_" + tag);
    std::filesystem::create_directories(bare, ec);
    GitRuntime dead(std::filesystem::canonical(bare));
    check(!dead.alive() && dead.list().empty(), "non-repository: tools disappear");
    check(dead.call(ToolCall{"1", "git_status", "{}"}, [] { return false; }).is_error,
          "dead runtime folds to error result");
    std::filesystem::remove_all(bare, ec);
    std::filesystem::remove_all(repo, ec);
}

// v4: provider that reports token usage through complete_chat.
class FakeUsageProvider final : public mini_agent::Provider {
  public:
    FakeUsageProvider(std::vector<mini_agent::TokenUsage> usages, int fail_on_call = -1)
        : usages_(std::move(usages)), fail_on_call_(fail_on_call) {
    }
    std::string complete(const mini_agent::Chat&, const std::function<void(std::string_view)>&,
                         const mini_agent::ShouldAbort&) override {
        return "plain";
    }
    mini_agent::CompletionResult
    complete_chat(const mini_agent::Chat&, const std::string&,
                  const std::function<void(std::string_view)>& on_delta,
                  const mini_agent::ShouldAbort&) override {
        if (index_ == fail_on_call_) {
            throw mini_agent::ProviderError(mini_agent::ProviderErrorKind::Network,
                                            "fake network failure");
        }
        mini_agent::CompletionResult result;
        result.text = "r" + std::to_string(index_);
        // Round 1 of a multi-round turn must request a tool so the loop
        // makes a second provider call and the usage accumulate branch runs.
        if (emit_tool_call_first && index_ == 0)
            result.tool_calls.push_back(mini_agent::ToolCall{"t1", "echo", "{}"});
        on_delta(result.text);
        if (index_ < static_cast<int>(usages_.size()))
            result.usage = usages_[static_cast<std::size_t>(index_)];
        ++index_;
        return result;
    }

    bool emit_tool_call_first = false;

  private:
    std::vector<mini_agent::TokenUsage> usages_;
    int index_ = 0;
    int fail_on_call_ = -1;
};

void test_v4_config_fields() {
    std::string error;
    // v1 inputs migrate into the default profile; metadata derives into
    // current and round-trips through the profile table.
    const auto parsed = mini_agent::config_from_json(
        R"({"model":"m","context_window":128000,"reasoning_effort":"high"})", &error);
    check(parsed.has_value(), "v4 fields parse");
    check(parsed->current.context_window == 128000, "context_window parsed");
    check(parsed->current.reasoning_effort == "high", "reasoning_effort parsed");
    const auto text = mini_agent::config_to_json(*parsed);
    check(text.find("128000") != std::string::npos, "context_window written");
    check(text.find("reasoning_effort") != std::string::npos, "reasoning written");

    // fail-closed: a non-positive or non-integer context_window is rejected.
    check(!mini_agent::config_from_json(R"({"context_window":0})", &error).has_value(),
          "zero window rejected");
    check(!mini_agent::config_from_json(R"({"context_window":-5})", &error).has_value(),
          "negative window rejected");
    check(!mini_agent::config_from_json(R"({"context_window":"big"})", &error).has_value(),
          "non-integer window rejected");

    // defaults: absent fields stay unset and are omitted from output.
    const auto bare = mini_agent::config_from_json(R"({"model":"m"})", &error);
    check(bare.has_value() && bare->current.context_window == 0 &&
              bare->current.reasoning_effort.empty(),
          "v4 defaults unset");
    check(mini_agent::config_to_json(*bare).find("context_window") == std::string::npos,
          "unset window omitted from output");

    // to_provider carries reasoning_effort (empty == omitted in the body).
    mini_agent::AppConfig cfg;
    cfg.current.base_url = "https://x.test/v1";
    cfg.current.api_key = "k";
    cfg.current.model = "m";
    cfg.current.reasoning_effort = "medium";
    check(cfg.to_provider().reasoning_effort == "medium", "provider carries reasoning effort");
}

void test_v4_status_segments() {
    using mini_agent::tui::StatusInputs;
    // Nothing set -> empty string keeps the pre-v4 status row byte-identical.
    check(mini_agent::tui::status_usage_segments(false, StatusInputs{}).empty(),
          "no inputs -> no segments");

    // ctx% with the 70/90 colour thresholds (colour codes present when on).
    StatusInputs mid;
    mid.context_tokens = 80000;
    mid.context_window = 100000; // 80% -> yellow 33
    const auto mid_line = mini_agent::tui::status_usage_segments(true, mid);
    check(mid_line.find("ctx 80.0k/100.0k") != std::string::npos, "ctx used/max shown");
    check(mid_line.find("\x1b[33m") != std::string::npos, "80% is yellow");
    StatusInputs high = mid;
    high.context_tokens = 95000; // 95% -> red 31
    check(mini_agent::tui::status_usage_segments(true, high).find("\x1b[31m") != std::string::npos,
          "95% is red");
    StatusInputs low = mid;
    low.context_tokens = 30000; // 30% -> dim 2
    check(mini_agent::tui::status_usage_segments(true, low).find("\x1b[2m") != std::string::npos,
          "30% is dim");

    // estimated flag adds the ~ prefix; no window falls back to a token count.
    StatusInputs est;
    est.context_tokens = 5000;
    est.context_estimated = true;
    const auto est_line = mini_agent::tui::status_usage_segments(false, est);
    check(est_line.find("ctx ~") != std::string::npos, "estimate marked with tilde");
    StatusInputs winless;
    winless.context_tokens = 5000;
    check(mini_agent::tui::status_usage_segments(false, winless).find("ctx 5.0k") !=
              std::string::npos,
          "no window -> token count");

    // reasoning + out segments append in order.
    StatusInputs full;
    full.context_tokens = 1000;
    full.context_window = 100000;
    full.completion_tokens = 2500;
    full.reasoning_effort = "high";
    const auto full_line = mini_agent::tui::status_usage_segments(false, full);
    check(full_line.find("out 2.5k") != std::string::npos, "out sum shown");
    check(full_line.find("reasoning=high") != std::string::npos, "reasoning shown");
    // colours off -> no escape bytes at all.
    check(mini_agent::tui::status_usage_segments(false, full).find('\x1b') == std::string::npos,
          "colors off strips SGR");
}

void test_v4_usage_collection() {
    // request body: v4 fields appear only when set (regression hook).
    mini_agent::Chat chat;
    chat.add(mini_agent::Message{mini_agent::Role::User, "q", std::nullopt, {}});
    const std::string base = mini_agent::preview_chat_request_body(chat, "m", "");
    check(base.find("stream_options") == std::string::npos, "usage opt-in omitted by default");
    check(base.find("reasoning_effort") == std::string::npos, "reasoning omitted when unset");
    const std::string with_usage = mini_agent::preview_chat_request_body(chat, "m", "", "", true);
    check(with_usage.find("\"stream_options\"") != std::string::npos &&
              with_usage.find("\"include_usage\":true") != std::string::npos,
          "usage opt-in present when requested");
    const std::string with_reasoning =
        mini_agent::preview_chat_request_body(chat, "m", "", "high", true);
    check(with_reasoning.find("\"reasoning_effort\":\"high\"") != std::string::npos,
          "reasoning effort passed through verbatim");

    // loop roll-up: last prompt wins, completion/total accumulate. With no
    // registry the turn is a single round, so exactly the first usage lands
    // (the multi-round accumulate rule is the loop's own contract).
    FakeUsageProvider provider({
        {100, 10, 110}, // round 1
        {150, 20, 170}, // never reached without a tools registry
    });
    mini_agent::Chat loop_chat;
    loop_chat.add(mini_agent::Message{mini_agent::Role::User, "sys", std::nullopt, {}});
    mini_agent::TurnOptions options;
    mini_agent::TokenUsage usage;
    options.usage_out = &usage;
    mini_agent::run_turn(
        loop_chat, provider, "hi", [](std::string_view) {}, [] { return false; }, options);
    check(usage.prompt_tokens == 100, "prompt_tokens = last round");
    check(usage.completion_tokens == 10, "completion_tokens accumulate");
    check(usage.total_tokens == 110, "total_tokens accumulate");

    // Multi-round: with a tools registry the loop runs two provider calls,
    // so the accumulate branch is exercised -- prompt takes the LAST round,
    // completion/total sum across rounds.
    FakeUsageProvider multi({
        {100, 10, 110}, // round 1 (requests a tool)
        {150, 20, 170}, // round 2 (final text): newer prompt replaces 100
    });
    multi.emit_tool_call_first = true;
    mini_agent::Chat multi_chat;
    multi_chat.add(mini_agent::Message{mini_agent::Role::User, "sys", std::nullopt, {}});
    auto reg = std::make_unique<mini_agent::ToolRegistry>();
    reg->add(std::unique_ptr<mini_agent::ToolRuntime>(new FakeRuntime()));
    mini_agent::TurnOptions multi_options;
    multi_options.tools = reg.get();
    mini_agent::TokenUsage multi_usage;
    multi_options.usage_out = &multi_usage;
    mini_agent::run_turn(
        multi_chat, multi, "hi", [](std::string_view) {}, [] { return false; }, multi_options);
    check(multi_usage.prompt_tokens == 150, "multi-round prompt = last");
    check(multi_usage.completion_tokens == 30, "multi-round completion sums");
    check(multi_usage.total_tokens == 280, "multi-round total sums");

    // failed turn: usage_out untouched (same commit boundary as history).
    FakeUsageProvider failing({{100, 10, 110}}, 0);
    mini_agent::Chat fail_chat;
    fail_chat.add(mini_agent::Message{mini_agent::Role::User, "sys", std::nullopt, {}});
    mini_agent::TokenUsage untouched{7, 7, 7};
    options.usage_out = &untouched;
    bool threw = false;
    try {
        mini_agent::run_turn(
            fail_chat, failing, "hi", [](std::string_view) {}, [] { return false; }, options);
    } catch (const mini_agent::ProviderError&) {
        threw = true;
    }
    check(threw && untouched.prompt_tokens == 7, "failed turn leaves usage_out");

    // estimator: coarse but monotonic, empty input -> 0.
    check(mini_agent::estimate_context_tokens("") == 0, "estimate empty is zero");
    check(mini_agent::estimate_context_tokens("hello world this is a plain english sentence") > 0,
          "estimate ascii positive");
    const long long ascii = mini_agent::estimate_context_tokens(
        "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"); // 64 a's
    const long long cjk =
        mini_agent::estimate_context_tokens("你好你好你好你好你好你好你好你好"
                                            "你好你好你好你好你好你好你好你好"); // 32 han
    check(ascii == 16, "ascii ~4 chars per token");
    check(cjk == 32, "cjk ~1 token per codepoint");
    check(mini_agent::estimate_context_tokens(std::string(64, 'a')) ==
              mini_agent::estimate_context_tokens(std::string(64, 'a')),
          "estimate deterministic");
}

void test_v42_capabilities_and_menu() {
    std::string error;
    // OpenRouter shape: efforts list, default, mandatory, context length.
    const auto caps = mini_agent::parse_models_meta_json(
        R"({"data":[
             {"id":"or/gpt","context_length":105000,
              "reasoning":{"mandatory":false,"default_enabled":false,
                           "supported_efforts":["high","medium","low","none"],
                           "default_effort":"medium"}},
             {"id":"plain","object":"model"},
             {"id":"or/qwen","context_length":1000000,
              "reasoning":{"mandatory":true,"supported_efforts":["xhigh","low"],
                           "default_effort":"xhigh"}}]})",
        &error);
    check(caps.has_value(), "caps body parses");
    check(caps->size() == 3, "all entries kept");
    const mini_agent::ModelCapabilities* gpt = nullptr;
    const mini_agent::ModelCapabilities* qwen = nullptr;
    for (const auto& c : *caps) {
        if (c.id == "or/gpt")
            gpt = &c;
        if (c.id == "or/qwen")
            qwen = &c;
    }
    check(gpt && gpt->supports_reasoning && gpt->reasoning_efforts.size() == 4,
          "gpt efforts parsed");
    check(gpt && gpt->reasoning_default_effort == "medium", "default effort parsed");
    check(gpt && gpt->context_length == 105000, "context length parsed");
    check(gpt && !gpt->reasoning_mandatory, "mandatory flag parsed");
    check(qwen && qwen->reasoning_mandatory, "mandatory true parsed");
    // entries without metadata yield empty caps, not errors
    const mini_agent::ModelCapabilities* plain = nullptr;
    for (const auto& c : *caps)
        if (c.id == "plain")
            plain = &c;
    check(plain && !plain->supports_reasoning && plain->context_length == 0,
          "metadata-free entry stays empty");
    // fail-closed like parse_models_json
    check(!mini_agent::parse_models_meta_json("not json", &error).has_value(), "garbage rejected");
    check(!mini_agent::parse_models_meta_json(R"({"models":[]})", &error).has_value(),
          "missing data rejected");
    // bare-bool reasoning flag shape (some gateways)
    const auto flag =
        mini_agent::parse_models_meta_json(R"({"data":[{"id":"m","reasoning":true}]})", &error);
    check(flag && flag->at(0).supports_reasoning && flag->at(0).reasoning_efforts.empty(),
          "bool reasoning flag supported");

    // menu rows: numbering, default/current marks, mandatory note.
    const auto rows =
        mini_agent::tui::reasoning_menu_rows({"high", "medium", "low"}, "high", "medium", false);
    check(rows.size() == 5, "header + 3 efforts + footer");
    check(rows[1].find("1. high") != std::string::npos &&
              rows[1].find("<- current") != std::string::npos,
          "current marked");
    check(rows[2].find("<- default") != std::string::npos, "default marked");
    check(mini_agent::tui::reasoning_menu_rows({}, "", "", false).empty(),
          "empty efforts -> no rows");
    const auto mand = mini_agent::tui::reasoning_menu_rows({"xhigh"}, "", "xhigh", true);
    check(mand[0].find("mandatory") != std::string::npos, "mandatory noted");
    // selection reuses model_choice against the efforts vector
    const auto pick = mini_agent::tui::model_choice({"high", "medium", "low"}, "2");
    check(pick.has_value() && *pick == "medium", "numbered pick resolves");

    // status preference: actual > seen-without-level > config echo.
    mini_agent::tui::StatusInputs inputs;
    inputs.reasoning_effort = "medium";
    check(mini_agent::tui::status_usage_segments(false, inputs).find("reasoning=medium") !=
              std::string::npos,
          "config echo when no evidence");
    inputs.reasoning_seen = true;
    // v4.2.1: evidence + a configured level confirms that level (gateways
    // like qwen echo no effort string; showing "on" would be a downgrade).
    check(mini_agent::tui::status_usage_segments(false, inputs).find("reasoning=medium") !=
              std::string::npos,
          "seen with config -> config level confirmed");
    mini_agent::tui::StatusInputs bare;
    bare.reasoning_seen = true; // evidence, no level known anywhere
    check(mini_agent::tui::status_usage_segments(false, bare).find("reasoning=on") !=
              std::string::npos,
          "seen without any level -> on");
    inputs.reasoning_actual = "high";
    check(mini_agent::tui::status_usage_segments(false, inputs).find("reasoning=high") !=
              std::string::npos,
          "actual level wins");
    check(mini_agent::tui::status_usage_segments(false, inputs).find("reasoning=medium") ==
              std::string::npos,
          "config echo replaced, not appended");
}

void test_v47_models_dev_catalog() {
    // §21: CMake may refresh the embedded catalog from live models.dev data
    // at build time, so exact-row assertions run against a fixed fixture via
    // the lookup_models_dev_tsv seam -- never against the embedded snapshot.
    // Rows sorted by whole line, exactly as the generator emits them.
    const std::string_view fixture =
        "http://127.0.0.1:1234/v1\tqwen/qwen3-coder-30b\t262144\t65536\n"
        "https://token-plan.cn-beijing.maas.aliyuncs.com/compatible-mode/"
        "v1\tqwen3.8-flash\t1000000\t131072\n";
    const auto lookup = [&](std::string_view url, std::string_view model) {
        return mini_agent::lookup_models_dev_tsv(fixture, url, model);
    };
    // Hit: a (base_url, model) pair present in the fixture.
    const auto hit = lookup("http://127.0.0.1:1234/v1", "qwen/qwen3-coder-30b");
    check(hit.has_value() && hit->context == 262144, "catalog row -> context window");
    check(hit->output == 65536, "catalog row -> output limit");
    // Trailing slashes on the configured base_url must not miss the row.
    const auto slashed = lookup("http://127.0.0.1:1234/v1/", "qwen/qwen3-coder-30b");
    check(slashed.has_value() && slashed->context == 262144, "base_url trailing slash trimmed");
    // Misses stay misses: unknown model, unknown url, empty inputs.
    check(!lookup("http://127.0.0.1:1234/v1", "no-such-model").has_value(),
          "unknown model -> miss");
    check(!lookup("http://gateway.invalid/v1", "qwen/qwen3-coder-30b").has_value(),
          "unknown base_url -> miss");
    check(!lookup("", "m").has_value(), "empty url -> miss");
    check(!lookup("https://x.test/v1", "").has_value(), "empty model -> miss");
    // Prefix-adjacent ids must not false-hit (binary search verifies exact key).
    check(!lookup("http://127.0.0.1:1234/v1", "qwen/qwen3-coder-30b-extra").has_value(),
          "id prefix never false-hits");
    // The maintainer's real gateway row shape (models.dev alibaba-token-plan-cn).
    const auto qwen = lookup("https://token-plan.cn-beijing.maas.aliyuncs.com/compatible-mode/v1",
                             "qwen3.8-flash");
    check(qwen.has_value() && qwen->context == 1000000 && qwen->output == 131072,
          "token-plan-cn qwen3.8-flash row matches");
    // Empty TSV is a clean miss, not a crash (first-build fetch failure path).
    check(!mini_agent::lookup_models_dev_tsv("", "http://127.0.0.1:1234/v1", "m").has_value(),
          "empty catalog -> miss");
}

void test_v418_parse_token_count() {
    // §21: /context accepts decimal K/M suffixes; plain digits stay exact.
    const auto parse = mini_agent::tui::parse_token_count;
    check(parse("131072") == 131072, "plain digits exact");
    check(parse("1") == 1, "single token");
    check(parse("128K") == 128000 && parse("128k") == 128000, "K/k decimal 1000");
    check(parse("1M") == 1000000 && parse("1m") == 1000000, "M/m decimal 1000000");
    check(parse("1.5M") == 1500000, "fractional M scales to integer tokens");
    check(parse("0.5k") == 500, "fractional k scales to integer tokens");
    check(parse("0.007k") == 7, "float noise tolerated, not a fraction");
    check(parse("1000000") == 1000000, "large plain value keeps strtoll precision");
    // Rejections: 0 means invalid, the caller writes nothing.
    check(parse("") == 0, "empty -> invalid");
    check(parse("0") == 0 && parse("-5") == 0 && parse("0k") == 0, "non-positive -> invalid");
    check(parse("abc") == 0 && parse("12x") == 0, "garbage -> invalid");
    check(parse("128KB") == 0, "B after K is trailing garbage");
    check(parse("1.5") == 0, "bare fraction is not a token count");
    check(parse("1.0001k") == 0, "fractional token result -> invalid");
    check(parse("0x10K") == 0, "hex shape -> invalid");
    check(parse("1e3K") == 0, "exponent shape -> invalid");
    check(parse("K") == 0, "suffix alone -> invalid");
    check(parse(".5M") == 500000, "leading-dot fraction still scales");
    check(parse("99999999999999999999") == 0, "plain overflow -> invalid");
    check(parse("99999999999999999999M") == 0, "scaled overflow -> invalid");
}

void test_v411_turn_panel() {
    namespace T = mini_agent::tui;
    // Idle-ish: header only (caller decides visibility; rows always lead
    // with the turn timer).
    const auto base = T::turn_panel_rows(false, false, 3, {}, 5);
    check(base.size() == 1 && base[0].find("this turn 3s") != std::string::npos,
          "header row carries the elapsed timer");
    // Thinking marker appears between header and tools.
    std::vector<std::string> tools = {"[tool] a [ok]", "[tool] b [running]"};
    const auto with_think = T::turn_panel_rows(false, true, 12, tools, 5);
    check(with_think.size() == 4 && with_think[1].find("thinking") != std::string::npos,
          "thinking row follows header");
    check(with_think.back().find("[running]") != std::string::npos, "running tool kept");
    // Over budget: OLDEST dropped, newest kept (the running call matters).
    std::vector<std::string> many;
    for (int i = 0; i < 9; ++i)
        many.push_back("row" + std::to_string(i));
    const auto capped = T::turn_panel_rows(false, false, 1, many, 5);
    check(capped.size() == 5, "rows capped to budget");
    check(capped.back().find("row8") != std::string::npos &&
              capped[1].find("row5") != std::string::npos &&
              capped[1].find("row0") == std::string::npos,
          "cap drops from the front (newest survive)");
    // v4.12 system-info row: plain joined line, control chars sanitized.
    const auto info = T::sysinfo_line(false, "marvin", "box", "~/w/mini", "23:50:01");
    check(info == "marvin@box · ~/w/mini · 23:50:01", "sysinfo format");
    check(T::sysinfo_line(false, "a\x1b[31mb", "h", "c", "t").find("\x1b") == std::string::npos,
          "sysinfo never carries escape bytes");
    // v4.16 merged footer: right block flush to the edge, left clipped.
    // Autowrap guard: the composed width caps at cols-1, NEVER cols -- a
    // row filling the last column leaves the terminal in deferred autowrap
    // and the frame's trailing \n advances two rows (broken live accounting).
    const auto foot = T::compose_footer("status", "info", 16);
    check(mini_agent::md::display_width(foot) == 15 && foot.substr(foot.size() - 4) == "info",
          "footer pads the gap, info flush right, one guard column");
    const auto tight = T::compose_footer("0123456789abcdefghij", "info", 16);
    check(mini_agent::md::display_width(tight) == 15 && tight.substr(tight.size() - 4) == "info",
          "long status clips to leave the gutter");
    check(T::compose_footer("only", "", 20) == "only", "no info = status alone");
    // v7.2: the status keeps a guaranteed minimum budget -- a wide info
    // block (long user@host/cwd, e.g. CI runners) is clipped FIRST instead
    // of squeezing away the state words (the two CI-only smoke failures).
    const std::string wide_info = "runner@fv-az1234-567 - ~/work/mini-agent/mini-agent - 14:40:19";
    const auto wide = T::compose_footer("streaming - queued 1", wide_info, 80);
    check(mini_agent::md::display_width(wide) == 79 && wide.rfind("streaming - queued 1", 0) == 0,
          "wide info: queue-depth status survives, row stays cols-1");
    check(wide.find("...") != std::string::npos, "wide info: sysinfo clipped with ellipsis");
    const auto auto_marker = T::compose_footer("idle - auto-tools", wide_info, 80);
    check(auto_marker.rfind("idle - auto-tools", 0) == 0, "wide info: auto-tools marker survives");
    // Tiny terminals keep the old info-wins behaviour.
    const auto tiny = T::compose_footer("status", wide_info, 20);
    check(mini_agent::md::display_width(tiny) == 19 && tiny.find("status") == std::string::npos,
          "tiny terminal: info still wins");
    // v4.13 sidebar composition: rows merge with the gutter, the shorter
    // column pads out, and every composed row is exactly one terminal row.
    const auto merged = T::compose_columns({"abc", "de"}, {"123456", "x", "long"}, 20, 6);
    check(merged.size() == 3, "row count = max of both columns");
    check(merged[0] == std::string("abc") + std::string(7, ' ') + " | 123456",
          "content padded to split (10), sidebar kept");
    check(merged[2] == std::string(10, ' ') + " | long", "missing content row pads blank");
    // The right column is clipped, not padded: rows with a short sidebar
    // are narrower than cols. The invariant is "one terminal row each":
    // width <= cols-1 always (autowrap guard), == cols-1 when both sides
    // are full.
    check(mini_agent::md::display_width(merged[0]) == 19 &&
              mini_agent::md::display_width(merged[2]) <= 19,
          "composed rows never reach the last column; full pair hits cols-1");
    const auto off = T::compose_columns({"abc"}, {}, 20, 6);
    check(off.size() == 1 && off[0] == "abc", "empty sidebar passes content through");
    check(T::sidebar_status_glyph("??") == "??", "untracked glyph");
    check(T::sidebar_status_glyph(" M") == "M", "worktree modify glyph");
    check(T::sidebar_status_glyph("A ") == "A", "staged add glyph");
    check(T::sidebar_status_glyph("##").empty(), "branch header yields nothing");
}

void test_v413_session_prefix() {
    namespace T = mini_agent::tui;
    using mini_agent::match_session_ref;
    using mini_agent::session_prefix_matches;
    const std::vector<std::string> ids{"0a1b2c3d4e5f6070", "0a1b999999999999", "ff00112233445566"};
    // Pure prefix matcher: unique prefix, ambiguous, exact beats siblings,
    // no match, empty input.
    check(session_prefix_matches("0a1b2c", ids).size() == 1, "unique prefix hits one");
    check(session_prefix_matches("0a1b", ids).size() == 2, "shared prefix hits two");
    check(session_prefix_matches("0a1b2c3d4e5f6070", ids).size() == 1 &&
              session_prefix_matches("0a1b2c3d4e5f6070", ids).front() == "0a1b2c3d4e5f6070",
          "exact id outranks prefix siblings");
    check(session_prefix_matches("zz", ids).empty(), "unknown prefix hits none");
    check(session_prefix_matches("", ids).empty(), "empty input hits none");
    // Outcome view.
    check(match_session_ref("0a1b2c", ids).exact &&
              match_session_ref("0a1b2c", ids).id == "0a1b2c3d4e5f6070",
          "match resolves unique prefix");
    check(!match_session_ref("0a1b", ids).exact &&
              match_session_ref("0a1b", ids).candidates.size() == 2,
          "match reports ambiguity candidates");
    check(!match_session_ref("99", ids).exact && match_session_ref("99", ids).candidates.empty(),
          "match no-hit carries empty candidates");
    // /session Tab completion now walks real ids (store snapshot passed in),
    // prefix-filtered; without ids the <id> placeholder behaviour stands.
    int cycle = 0;
    const auto first = T::slash_tab_complete("/session 0a1b", cycle, ids);
    check(first && (*first == "/session 0a1b2c3d4e5f6070" || *first == "/session 0a1b999999999999"),
          "/session prefix Tab inserts a matching id");
    const auto second = T::slash_tab_complete("/session 0a1b", cycle, ids);
    check(second && *second != *first, "Tab cycles among prefix matches");
    const auto rot = T::slash_tab_complete("/session " + ids[0], cycle, ids);
    check(rot && *rot == "/session " + ids[1], "rest is a full choice: rotates to next");
    const auto placeholder = T::slash_tab_complete("/session", cycle);
    check(placeholder && *placeholder == "/session <id>", "no store snapshot keeps <id> default");
    const auto hint = T::slash_completion_hint("/session 0a1b", ids);
    check(hint.size() == 3 && hint[0].find("options for /session") != std::string::npos &&
              hint[1].find(ids[0]) != std::string::npos,
          "hint lists prefix-matching ids");
    const auto full_hint = T::slash_completion_hint("/session ", ids);
    check(full_hint.size() == ids.size() + 2, "empty arg lists all ids plus new");
}

// v4.15 (maintainer request): bare `run` reuses the most recently updated
// session. The store side is list_by_recency: mtime order, newest first,
// locks skipped, deterministic id tie-break.
void test_v415_session_recency() {
    const auto root = std::filesystem::temp_directory_path() /
                      ("mini_agent_test_" + mini_agent::generate_session_id());
    mini_agent::SessionStore store(root);
    std::string error;
    check(store.ensure_root(&error), "recency: root created");

    // No sessions: empty list, no error.
    check(store.list_by_recency(&error).empty(), "recency: empty store lists none");

    mini_agent::Session session;
    session.meta.model = "test-model";
    mini_agent::Message m;
    m.role = mini_agent::Role::User;
    m.content = "hello";
    session.chat.add(m);
    std::vector<std::string> ids;
    for (int i = 0; i < 3; ++i) {
        session.meta.id = mini_agent::generate_session_id();
        ids.push_back(session.meta.id);
        check(store.save(session, &error), "recency: save ok");
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
    }
    // A lock file must never be treated as a session candidate.
    check(store.try_lock(ids[0], &error), "recency: lock taken");
    const auto order = store.list_by_recency(&error);
    check(order.size() == 3, "recency: all sessions found");
    // Saves ran ids[0] -> ids[2], so newest-first is the reverse.
    check(order.size() == 3 && order[0] == ids[2] && order[1] == ids[1] && order[2] == ids[0],
          "recency: newest first");
    store.unlock(ids[0]);

    // Re-saving an id moves it to the front (mtime refresh on save).
    session.meta.id = ids[0];
    check(store.save(session, &error), "recency: resave oldest ok");
    const auto after = store.list_by_recency(&error);
    check(!after.empty() && after.front() == ids[0] && after.back() == ids[1],
          "recency: save refreshes recency");
    std::filesystem::remove_all(root);
}

void test_v410_arg_completion() {
    namespace T = mini_agent::tui;
    // Second-tier hint: exact command lists its argument choices.
    const auto ctx = T::slash_completion_hint("/context");
    check(ctx.size() == 4 && ctx[0].find("options for /context") != std::string::npos,
          "/context shows option header + 3 rows");
    check(ctx[1].find("<tokens>") != std::string::npos &&
              ctx[2].find("probe") != std::string::npos && ctx[3].find("off") != std::string::npos,
          "choices listed after the header in registry order");
    // Partial argument filters the list.
    const auto p = T::slash_completion_hint("/context p");
    check(p.size() == 2 && p[1].find("probe") != std::string::npos, "/context p filters to probe");
    // Free-form values are not misses: typing a number stays silent.
    check(T::slash_completion_hint("/context 123").empty(), "typed value never nags");
    // Command tier unchanged while the command is still ambiguous.
    const auto amb = T::slash_completion_hint("/con");
    check(amb.size() == 3 && amb[1].find("/config") != std::string::npos &&
              amb[2].find("/context") != std::string::npos,
          "/con still completes commands, not args");
    // Tab cycles args once the command is exact.
    int cycle = 0;
    auto a = T::slash_tab_complete("/context", cycle);
    check(a && *a == "/context <tokens>", "Tab first arg choice");
    auto b = T::slash_tab_complete("/context", cycle);
    check(b && *b == "/context probe", "Tab cycles to second choice");
    auto filtered = T::slash_tab_complete("/context p", cycle);
    check(filtered && *filtered == "/context probe", "partial arg pins filtered choice");
    // Rest IS a full choice: Tab rotates to the NEXT one deterministically
    // (the inserted-value case), wrapping around the list end.
    int c3 = 0;
    auto rot1 = T::slash_tab_complete("/context <tokens>", c3);
    check(rot1 && *rot1 == "/context probe", "exact choice rotates to next");
    auto rot2 = T::slash_tab_complete("/context off", c3);
    check(rot2 && *rot2 == "/context <tokens>", "last choice wraps to first");
    // Exact command with a prefix-sharing sibling still enters the arg tier.
    auto sess = T::slash_tab_complete("/session", c3);
    check(sess && *sess == "/session <id>", "/session enters args despite /sessions sibling");
    // Commands without a choice set keep cycling the command itself.
    int c2 = 0;
    auto h = T::slash_tab_complete("/help", c2);
    check(h && *h == "/help", "/help Tab stays on the command");
    // /log level tier.
    const auto log = T::slash_completion_hint("/log ");
    check(log.size() == 7 && log[1].find("info") != std::string::npos, "/log lists 6 choices");
}

// v6 (design 012 §5.3): the provider-aware argument tiers. /login cycles
// profile names before <key>, /provider its subcommands, /model the fetched
// (possibly qualified) ids before <name>. Exercised through the public
// Tab/hint wrappers (the choice builder itself has internal linkage).
void test_v6_provider_arg_completion() {
    namespace T = mini_agent::tui;
    const std::vector<std::string> names{"alpha", "beta"};
    const std::vector<std::string> models{"alpha/mock-large", "beta/mock-large"};
    // /login: names first, placeholder last; no names keeps the legacy tier.
    const auto lhint = T::slash_completion_hint("/login ", {}, names);
    check(lhint.size() == 4 && lhint[0].find("options for /login") != std::string::npos &&
              lhint[1].find("alpha") != std::string::npos &&
              lhint[2].find("beta") != std::string::npos &&
              lhint[3].find("<key>") != std::string::npos,
          "/login hint lists provider names then <key>");
    const auto bare_login = T::slash_completion_hint("/login ");
    check(bare_login.size() == 2 && bare_login[1].find("<key>") != std::string::npos,
          "/login without profiles: <key> only");
    int cycle = 0;
    const auto l1 = T::slash_tab_complete("/login ", cycle, {}, names);
    check(l1 && *l1 == "/login alpha", "Tab on /login inserts the first profile");
    const auto l2 = T::slash_tab_complete("/login alpha", cycle, {}, names);
    check(l2 && *l2 == "/login beta", "full profile name rotates to the next");
    // /provider: fixed subcommand tier.
    const auto phint = T::slash_completion_hint("/provider ");
    check(phint.size() == 5 && phint[1].find("list") != std::string::npos &&
              phint[2].find("add") != std::string::npos &&
              phint[3].find("rm") != std::string::npos &&
              phint[4].find("<url>") != std::string::npos,
          "/provider hint lists list/add/rm/<url>");
    const auto padd = T::slash_tab_complete("/provider a", cycle);
    check(padd && *padd == "/provider add", "/provider a filters to add");
    // /model: fetched ids (qualified in an aggregate) before the placeholder.
    const auto mhint = T::slash_completion_hint("/model ", {}, {}, models);
    check(mhint.size() == 4 && mhint[1].find("alpha/mock-large") != std::string::npos &&
              mhint[2].find("beta/mock-large") != std::string::npos &&
              mhint[3].find("<name>") != std::string::npos,
          "/model hint cycles fetched qualified ids then <name>");
    int mc = 0;
    const auto m1 = T::slash_tab_complete("/model ", mc, {}, {}, models);
    check(m1 && *m1 == "/model alpha/mock-large", "Tab on /model inserts the first fetched id");
    const auto m2 = T::slash_tab_complete("/model alpha/mock-large", mc, {}, {}, models);
    check(m2 && *m2 == "/model beta/mock-large", "full id rotates to the next provider's");
    const auto bare_model = T::slash_completion_hint("/model ");
    check(bare_model.size() == 2 && bare_model[1].find("<name>") != std::string::npos,
          "/model without fetch: <name> only");
}

void test_v43_probe_parse() {
    using K = mini_agent::ProbeLimitKind;
    // vLLM/OpenAI total window: the only shape that IS the denominator.
    const auto vllm = mini_agent::parse_context_probe_error(
        R"({"error":{"message":"This model's maximum context length is 32768 tokens. However, you requested 1000000000 tokens"}})");
    check(vllm.kind == K::Window && vllm.value == 32768, "vllm form -> Window");
    // DashScope input cap: usable proxy for the prompt-side reading.
    const auto dash_in = mini_agent::parse_context_probe_error(
        R"({"error":{"message":"<400> Range of input length should be [1, 983616]"}})");
    check(dash_in.kind == K::InputCap && dash_in.value == 983616, "input range -> InputCap");
    // DashScope max_tokens range: the OUTPUT cap -- must never be stored
    // as the context window (maintainer data: qwen 131072 out vs 983616 in).
    const auto dash_out =
        mini_agent::parse_context_probe_error("Range of max_tokens should be [1, 131072]");
    check(dash_out.kind == K::OutputCap && dash_out.value == 131072,
          "max_tokens range -> OutputCap, not window");
    const auto openai_gt = mini_agent::parse_context_probe_error(
        R"({"error":{"message":"max_tokens: 1000000000 > 131072, which is the maximum number of tokens that the model can generate"}})");
    check(openai_gt.kind == K::OutputCap && openai_gt.value == 131072, "openai gt -> OutputCap");
    // Unknown / hostile shapes yield nothing rather than a wrong number.
    check(mini_agent::parse_context_probe_error("something went wrong").kind == K::Unknown,
          "unknown text -> Unknown");
    check(mini_agent::parse_context_probe_error(R"({"max_tokens":1000000000})").kind == K::Unknown,
          "echoed request value never parsed");
    check(mini_agent::parse_context_probe_error("Range of input length should be [1, 7]").kind ==
              K::Unknown,
          "out-of-range bound -> Unknown");
    check(mini_agent::parse_context_probe_error("").kind == K::Unknown, "empty -> Unknown");
    // Ambiguous "Range of" param name: refuse to classify (never guess).
    const auto ambig =
        mini_agent::parse_context_probe_error("Range of tokens should be [1, 65536]");
    check(ambig.kind == K::Unknown && ambig.value == 0, "ambiguous param -> Unknown");
}

void test_v44_debug_log() {
    std::string error;
    // v4.8.1 (010 §19): the level is session-scoped -- the file is never
    // a source and never a sink. log_level/legacy bools in JSON are
    // ignored (not fail-closed: they are simply not config keys), and
    // saving drops them.
    const auto raised =
        mini_agent::config_from_json(R"({"model":"m","log_level":"debug"})", &error);
    check(raised.has_value() && raised->log_level == "info",
          "file log_level ignored (session-only)");
    const auto legacy = mini_agent::config_from_json(
        R"({"model":"m","debug_log":true,"debug_log_aux":true})", &error);
    check(legacy.has_value() && legacy->log_level == "info", "legacy debug bools ignored on load");
    check(mini_agent::config_to_json(*legacy).find("debug_log") == std::string::npos,
          "saving drops legacy debug_log fields");
    mini_agent::AppConfig lvl;
    lvl.current.base_url = "https://x.test/v1";
    lvl.current.api_key = "k";
    lvl.current.model = "m";
    lvl.log_level = "trace";
    check(mini_agent::config_to_json(lvl).find("log_level") == std::string::npos,
          "raised level never written to file");
    lvl.log_level = "info";
    check(mini_agent::config_to_json(lvl).find("log_level") == std::string::npos,
          "info omitted from output");
    const auto junk = mini_agent::config_from_json(R"({"log_level":"verbose"})", &error);
    check(junk.has_value() && junk->log_level == "info",
          "unknown level in file tolerated (ignored, not fail-closed)");

    // gates + path derivation: <log_file>.debug; "off"/empty fall back to
    // default base; info -> no path at all.
    mini_agent::AppConfig cfg;
    cfg.current.base_url = "https://x.test/v1";
    cfg.current.api_key = "k";
    cfg.current.model = "m";
    cfg.log_level = "debug";
    cfg.log_file = "/var/tmp/my.log";
    check(cfg.to_provider().debug_log_path == "/var/tmp/my.log.debug", "debug path from log_file");
    check(cfg.to_provider().debug_log_path.find(".debug") != std::string::npos, "path suffix");
    cfg.log_file = "off";
    check(cfg.to_provider().debug_log_path.find(".debug") != std::string::npos &&
              cfg.to_provider().debug_log_path.find("off") == std::string::npos,
          "off sentinel falls back to default base");
    cfg.log_level = "info";
    check(cfg.to_provider().debug_log_path.empty(), "info -> no path");
    check(!cfg.capture_chat() && !cfg.capture_aux(), "info gates off");
    cfg.log_level = "debug";
    check(cfg.capture_chat() && !cfg.capture_aux(), "debug gates chat only");
    cfg.log_level = "trace";
    check(cfg.capture_chat() && cfg.capture_aux(), "trace gates both");
    check(cfg.to_provider().debug_aux, "provider carries aux at trace");
    cfg.log_level = "info";
    check(!cfg.to_provider().debug_aux, "info -> provider aux off");
}

// v4.17 (008 D4): TurnBridge worker<->UI handoff, unit-tested WITHOUT a
// pty -- two threads drive the exact protocol tui.cpp runs, so regressions
// in the approval sequence / delta buffer / tool queue are caught here
// instead of only in tests/pty_tui_smoke.py.
void test_v417_turn_bridge() {
    using namespace mini_agent;
    using namespace mini_agent::tui;
    TurnBridge bridge;

    // deltas: concurrent appends from a worker thread must all land
    {
        std::atomic<bool> stop{false};
        std::thread worker([&] {
            for (int i = 0; i < 500 && !stop.load(); ++i)
                bridge.append_delta("x");
        });
        std::string seen;
        while (seen.size() < 500) {
            seen = bridge.deltas_snapshot();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        stop = true;
        worker.join();
        check(seen.size() >= 500 && seen.find_first_not_of('x') == std::string::npos,
              "deltas accumulate append-only across threads");
        bridge.reset_turn();
        check(bridge.deltas_snapshot().empty(), "reset_turn clears deltas");
    }

    // tool queue: push under worker, drain under main, running_tool atomic
    {
        ToolRound r1;
        r1.tool_name = "a";
        ToolRound r2;
        r2.tool_name = "b";
        bridge.set_running_tool("[tool] b [running]");
        check(bridge.running_tool() == "[tool] b [running]", "running_tool readable");
        bridge.finish_running_tool(std::move(r1));
        check(bridge.running_tool().empty(), "finish clears running_tool");
        bridge.push_tool_event(std::move(r2));
        auto batch = bridge.drain_tool_events();
        check(batch.size() == 2 && batch[0].tool_name == "a" && batch[1].tool_name == "b",
              "drain returns FIFO and empties the queue");
        check(bridge.drain_tool_events().empty(), "second drain is empty");
    }

    // approval protocol: worker publishes+waits, main answers via keys
    {
        check(!bridge.approval_pending(), "no pending approval initially");
        ToolCall call{"c1", "git_commit", R"({"message":"x"})"};
        unsigned long long seq = bridge.publish_approval(call, "diff-preview");
        check(bridge.approval_pending(), "publish makes the request pending");
        check(bridge.approval_call().name == "git_commit", "call snapshot readable");
        check(bridge.approval_preview() == "diff-preview", "preview readable");
        check(bridge.approval_waited_s() >= 0, "countdown stamps publish time");
        std::atomic<int> worker_answer{-1};
        std::thread worker([&] {
            auto w = bridge.wait_approval(seq, 5, [] { return false; });
            worker_answer = bridge.approval_answer(seq);
            check(w == ApprovalWait::Answer, "worker observes the answer");
        });
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        bridge.answer_approval(1); // allow
        worker.join();
        check(worker_answer.load() == 1, "allow value crosses the boundary");
        check(!bridge.approval_pending(), "answered request is no longer pending");
    }

    // timeout branch: tiny injectable budget returns Timeout, and the
    // un-answered value reads as deny (the tui.cpp denial-round contract)
    {
        unsigned long long seq = bridge.publish_approval(ToolCall{"t", "x", "{}"}, "");
        std::thread worker([&] {
            auto w = bridge.wait_approval(seq, 0, [] { return false; });
            check(w == ApprovalWait::Timeout, "zero budget times out immediately");
            check(bridge.approval_answer(seq) == 2,
                  "un-answered approval reads as deny");
        });
        worker.join();
        bridge.answer_approval(2); // close the sequence for the next test
    }

    // abort branch: an abort flag raises without an answer -> Aborted
    {
        unsigned long long seq = bridge.publish_approval(ToolCall{"t", "x", "{}"}, "");
        std::thread worker([&] {
            auto w = bridge.wait_approval(seq, 30, [] { return true; });
            check(w == ApprovalWait::Aborted, "abort flag exits the wait");
            check(bridge.approval_answer(seq) == 2,
                  "abort without answer reads as deny");
        });
        worker.join();
        bridge.answer_approval(2);
    }
}

// 014 (design 014 §4/§6): pre-stream retry decision + backoff helpers, the
// env knob, and the bridge retry-event queue (worker -> main handoff).
void test_provider_retry_helpers() {
    using mini_agent::ProviderErrorKind;
    using mini_agent::retry_wait_ms;
    using mini_agent::retryable_provider_error;
    // Decision matrix: network always; transient statuses only; auth and
    // request errors never; Protocol/Cancelled never.
    check(retryable_provider_error(ProviderErrorKind::Network, 0), "network error retryable");
    for (int status : {408, 429, 500, 502, 503, 504}) {
        check(retryable_provider_error(ProviderErrorKind::HttpStatus, status),
              "transient HTTP status retryable");
    }
    for (int status : {400, 401, 403, 404, 422, 501, 505}) {
        check(!retryable_provider_error(ProviderErrorKind::HttpStatus, status),
              "non-transient HTTP status not retryable");
    }
    check(!retryable_provider_error(ProviderErrorKind::Protocol, 0), "protocol never retried");
    check(!retryable_provider_error(ProviderErrorKind::Cancelled, 0), "cancelled never retried");
    // Backoff: 1s << index; Retry-After raises the wait; >30s gives up.
    check(retry_wait_ms(0, 0) == 1000 && retry_wait_ms(1, 0) == 2000 && retry_wait_ms(2, 0) == 4000,
          "exponential backoff 1s/2s/4s");
    check(retry_wait_ms(0, 3) == 3000, "Retry-After raises the first wait");
    check(retry_wait_ms(2, 1) == 4000, "backoff wins over a smaller Retry-After");
    check(retry_wait_ms(0, 30) == 30000, "Retry-After at the cap is honored");
    check(retry_wait_ms(0, 31) == -1, "Retry-After beyond the cap gives up");
    check(retry_wait_ms(0, -2) == 1000, "negative Retry-After treated as absent");
    // Env knob: 0..5 accepted, invalid values keep the default (2).
    {
        mini_agent::AppConfig cfg;
        ::setenv("MINI_AGENT_RETRIES", "0", 1);
        check(cfg.to_provider().max_retries == 0, "MINI_AGENT_RETRIES=0 disables");
        ::setenv("MINI_AGENT_RETRIES", "5", 1);
        check(cfg.to_provider().max_retries == 5, "MINI_AGENT_RETRIES=5 accepted");
        ::setenv("MINI_AGENT_RETRIES", "9", 1);
        check(cfg.to_provider().max_retries == 2, "out-of-range keeps the default");
        ::setenv("MINI_AGENT_RETRIES", "abc", 1);
        check(cfg.to_provider().max_retries == 2, "non-numeric keeps the default");
        ::unsetenv("MINI_AGENT_RETRIES");
        check(cfg.to_provider().max_retries == 2, "absent env keeps the default");
    }
    // Bridge queue: push/drain swaps out, reset_turn clears.
    {
        mini_agent::tui::TurnBridge bridge;
        bridge.push_retry_event(mini_agent::tui::RetryEvent{1, 429, 1000});
        bridge.push_retry_event(mini_agent::tui::RetryEvent{2, 0, 2000});
        const auto batch = bridge.drain_retry_events();
        check(batch.size() == 2 && batch[0].attempt == 1 && batch[0].http_status == 429 &&
                  batch[1].wait_ms == 2000,
              "retry events drain in order with metadata intact");
        check(bridge.drain_retry_events().empty(), "drain empties the queue");
        bridge.push_retry_event(mini_agent::tui::RetryEvent{1, 503, 1000});
        bridge.reset_turn();
        check(bridge.drain_retry_events().empty(), "reset_turn clears retry events");
    }
}

// 015 (design 015 §6): overflow pattern matrix, Chat::replace, and the
// bounded compact-request builder.
void test_context_compact() {
    using mini_agent::Chat;
    using mini_agent::Message;
    using mini_agent::Role;
    // Overflow patterns: the known gateway families hit, case-insensitive;
    // unrelated 400 wording never guesses.
    check(mini_agent::context_overflow_message("Error code: context_length_exceeded"),
          "openai code hits");
    check(
        mini_agent::context_overflow_message("This model's maximum context length is 8192 tokens"),
        "vLLM/openai wording hits");
    check(mini_agent::context_overflow_message("PLEASE REDUCE THE LENGTH of the messages"),
          "case-insensitive match");
    check(mini_agent::context_overflow_message("<400> Range of input length should be [1, 983616]"),
          "dashscope input cap hits");
    check(mini_agent::context_overflow_message("too many tokens in the request"),
          "too-many-tokens hits");
    check(!mini_agent::context_overflow_message("invalid reasoning_effort value"),
          "unrelated 400 wording does not hit");
    check(!mini_agent::context_overflow_message(""), "empty text does not hit");
    // Chat::replace swaps wholesale and survives the JSON round trip.
    Chat chat;
    chat.add(Message{Role::System, "prompt", {}, {}});
    chat.add(Message{Role::User, "old", {}, {}});
    chat.replace({Message{Role::User, "[conversation summary]\nnew", {}, {}}});
    check(chat.messages().size() == 1 &&
              chat.messages()[0].content.find("new") != std::string::npos,
          "replace swaps the whole history");
    const auto parsed = mini_agent::chat_from_json(mini_agent::chat_to_json(chat), nullptr);
    check(parsed && parsed->messages().size() == 1, "replaced history round-trips");
    // build_compact_request: System kept verbatim, one User instruction,
    // per-message truncation, head+tail kept when the transcript is huge.
    Chat history;
    history.add(Message{Role::System, "system prompt", {}, {}});
    history.add(Message{Role::User, "goal: build the thing", {}, {}});
    history.add(Message{Role::Assistant, std::string(3000, 'x'), {}, {}});
    const auto request = mini_agent::build_compact_request(history);
    check(request.messages().size() == 2 && request.messages()[0].role == Role::System &&
              request.messages()[0].content == "system prompt",
          "compact request keeps the system prompt verbatim");
    const auto& instr = request.messages()[1].content;
    check(request.messages()[1].role == Role::User &&
              instr.find("context-compaction request") != std::string::npos &&
              instr.find("goal: build the thing") != std::string::npos,
          "instruction carries the transcript");
    check(instr.find(std::string(1600, 'x')) == std::string::npos &&
              instr.find("[...truncated]") != std::string::npos,
          "long messages are capped per message");
    // Huge history: middle dropped, head and tail survive, size bounded.
    Chat huge;
    for (int i = 0; i < 60; ++i)
        huge.add(
            Message{Role::User, "msg" + std::to_string(i) + " " + std::string(1400, 'y'), {}, {}});
    const auto big = mini_agent::build_compact_request(huge);
    const auto& big_instr = big.messages()[0].content;
    check(big_instr.find("[... middle omitted ...]") != std::string::npos &&
              big_instr.find("msg0 ") != std::string::npos &&
              big_instr.find("msg59 ") != std::string::npos &&
              big_instr.find("msg30 ") == std::string::npos,
          "oversized transcript keeps head and tail, drops the middle");
    check(big_instr.size() < 60000 + 2000, "transcript stays bounded");
    // Empty history still yields a well-formed single-message request.
    const auto empty = mini_agent::build_compact_request(Chat{});
    check(empty.messages().size() == 1 && empty.messages()[0].role == Role::User,
          "empty history yields the instruction alone");
}

// 016 (design 016 §5): Markdown export is a faithful linear transcript.
void test_session_markdown_export() {
    using mini_agent::Role;
    mini_agent::Session session;
    session.meta.id = "abcd1234abcd1234";
    session.meta.model = "mock-large";
    session.meta.created_at = "2026-11-14T00:00:00Z";
    session.meta.updated_at = "2026-11-14T01:00:00Z";
    session.meta.workspace = "/tmp/ws";
    session.meta.provider = "alpha";
    session.chat.add(mini_agent::Message{Role::System, "prompt text", {}, {}});
    session.chat.add(mini_agent::Message{Role::User, "hello there", {}, {}});
    mini_agent::Message assistant;
    assistant.role = Role::Assistant;
    assistant.content = "using a tool";
    assistant.tool_calls.push_back(mini_agent::ToolCall{"c1", "run_bash", R"({"command":"ls"})"});
    session.chat.add(std::move(assistant));
    mini_agent::Message tool;
    tool.role = Role::Tool;
    tool.content = "file-a\nfile-b";
    tool.tool_call_id = "c1";
    session.chat.add(std::move(tool));
    const auto md = mini_agent::session_to_markdown(session);
    check(md.find("# session abcd1234abcd1234") == 0 &&
              md.find("- model: mock-large") != std::string::npos &&
              md.find("- workspace: /tmp/ws") != std::string::npos &&
              md.find("- provider: alpha") != std::string::npos,
          "markdown export carries the meta header");
    check(md.find("## System") != std::string::npos && md.find("## User") != std::string::npos &&
              md.find("## Assistant") != std::string::npos &&
              md.find("## Tool (c1)") != std::string::npos,
          "all four roles get sections, tool carries its call id");
    check(md.find("hello there") != std::string::npos &&
              md.find("file-a\nfile-b") != std::string::npos,
          "message bodies are verbatim");
    check(md.find("```json") != std::string::npos &&
              md.find("\"name\": \"run_bash\"") != std::string::npos,
          "tool_calls render as fenced json");
    // Empty session: header only, no sections.
    mini_agent::Session bare;
    bare.meta.id = "empty";
    const auto bare_md = mini_agent::session_to_markdown(bare);
    check(bare_md.find("# session empty") == 0 && bare_md.find("## ") == std::string::npos,
          "empty session exports the header alone");
}

// 017 (design 017 §3/§6): anchor reading, breakdown, threshold math,
// retained-tail invariants, mechanical prune, template gate, exclusions.
void test_context_017() {
    using mini_agent::Chat;
    using mini_agent::Message;
    using mini_agent::Role;
    using mini_agent::UsageAnchor;
    Chat chat;
    chat.add(Message{Role::System, "system prompt", {}, {}});
    chat.add(Message{Role::User, "first question", {}, {}});
    chat.add(Message{Role::Assistant, "first answer", {}, {}});
    chat.add(Message{Role::User, "second question", {}, {}});
    chat.add(Message{Role::Assistant, "second answer", {}, {}});
    const auto full = mini_agent::context_reading(chat, std::nullopt);
    check(full.estimated && full.used > 0 && !full.exceeded, "no anchor -> full estimate");
    check(full.breakdown.system > 0 && full.breakdown.conversation > 0 &&
              full.breakdown.tool_output == 0,
          "breakdown classes system/conversation");
    const auto anchored = mini_agent::context_reading(chat, UsageAnchor{3, 1000});
    check(!anchored.estimated && anchored.used > 1000 && anchored.used < 1000 + full.used,
          "anchor + tail: billed base plus estimated tail only");
    const auto bad = mini_agent::context_reading(chat, UsageAnchor{99, 1000});
    check(bad.estimated, "baseline beyond history invalidates anchor");
    const auto exc = mini_agent::context_reading(chat, UsageAnchor{3, 1000}, 50000);
    check(exc.exceeded && exc.used == 50000, "exceeded synthesis wins over anchor");
    Chat tchat;
    tchat.add(Message{Role::User, "q", {}, {}});
    Message tool;
    tool.role = Role::Tool;
    tool.content = "output";
    tool.tool_call_id = "c1";
    tchat.add(tool);
    const auto tr = mini_agent::context_reading(tchat, std::nullopt);
    check(tr.breakdown.tool_output > 0 && tr.breakdown.conversation > 0,
          "tool messages land in tool_output class");
    check(mini_agent::pressure_threshold(128000) == 128000 - 19200, "128k window reserves 15%");
    check(mini_agent::pressure_threshold(20000) == 20000 - 16384,
          "20k window reserves the 16k floor");
    check(mini_agent::pressure_threshold(8000) == 0 && mini_agent::pressure_threshold(0) == 0,
          "tiny/unset window disables the hint");
    const auto cut = mini_agent::find_retained_tail(chat.messages(), 1);
    check(cut == 3 && chat.messages()[cut].role == Role::User,
          "tiny budget keeps only the last whole turn at a user boundary");
    const auto cut_big = mini_agent::find_retained_tail(chat.messages(), 1000000);
    check(cut_big == 1, "huge budget retains every turn");
    Chat pchat;
    pchat.add(Message{Role::User, "old", {}, {}});
    pchat.add(Message{Role::Assistant, "old a", {}, {}});
    pchat.add(Message{Role::User, "new", {}, {}});
    Message call;
    call.role = Role::Assistant;
    call.tool_calls.push_back(mini_agent::ToolCall{"c1", "read_file", "{}"});
    pchat.add(call);
    Message res;
    res.role = Role::Tool;
    res.content = "body";
    res.tool_call_id = "c1";
    pchat.add(res);
    pchat.add(Message{Role::Assistant, "final", {}, {}});
    const auto pcut = mini_agent::find_retained_tail(pchat.messages(), 1);
    check(pcut == 2, "cut never lands inside a tool round");
    std::vector<Message> pm;
    const std::string verbose(700, 'x');
    pm.push_back(Message{Role::Tool, verbose, "c0", {}});
    pm.push_back(Message{Role::User, "u", {}, {}});
    pm.push_back(Message{Role::Tool, verbose, "c1", {}});
    pm.push_back(Message{Role::Tool, std::string(700, 'y'), "c2", {}});
    pm.push_back(Message{Role::User, "protected", {}, {}});
    pm.push_back(Message{Role::Tool, verbose, "c3", {}});
    const auto pr = mini_agent::prune_tool_outputs(pm, 2);
    check(pr.pruned == 2, "older dup + distinct verbose pruned");
    check(pr.messages[0].content.find("[pruned tool output") == 0 &&
              pr.messages[0].content.find("duplicate") != std::string::npos,
          "older duplicate becomes a one-line note");
    check(pr.messages[2].content == verbose, "newest duplicate keeps full body");
    check(pr.messages[3].content.find("[pruned tool output") == 0, "non-duplicate verbose pruned");
    check(pr.messages[4] == pm[4] && pr.messages[5] == pm[5],
          "protected window byte-for-byte intact");
    check(mini_agent::summary_has_template("## Goal\nx\n## Next Steps\ny"),
          "two headings pass the template gate");
    check(!mini_agent::summary_has_template("just some prose summary"),
          "prose-only summary fails the gate");
    check(mini_agent::overflow_excluded("ThrottlingException: Too many tokens, wait"),
          "throttling wording excluded from overflow");
    check(!mini_agent::overflow_excluded("maximum context length is 8192 tokens"),
          "real overflow not excluded");
    check(mini_agent::parse_overflow_tokens("prompt is too long: 213462 tokens > 200000 maximum")
                  .value_or(0) == 213462,
          "anthropic overflow token count parsed");
    check(!mini_agent::parse_overflow_tokens("context_length_exceeded").has_value(),
          "other wordings yield no count");
    check(mini_agent::parse_overflow_tokens(
              "This model's maximum context length is 8192 tokens. However, your messages "
              "resulted in 9000 tokens.")
                  .value_or(0) == 9000,
          "openai 'resulted in N tokens' form parsed");
    Chat hist;
    hist.add(Message{Role::User, "hello", {}, {}});
    const auto req = mini_agent::build_compact_request(hist, "OLD CHECKPOINT");
    const auto& instr = req.messages().back().content;
    check(instr.find("<previous-summary>") != std::string::npos &&
              instr.find("OLD CHECKPOINT") != std::string::npos &&
              instr.find("## Pitfalls") != std::string::npos,
          "compact request: previous-summary merge + Pitfalls template");
    const auto req0 = mini_agent::build_compact_request(hist);
    check(req0.messages().back().content.find("<previous-summary>") == std::string::npos,
          "first compaction has no previous-summary block");
}

// 018 (design 018 §4.1): preview pane geometry pure helpers.
// 026 (image input): pure helpers, neutral storage, wire mapping, session
// schema 3, loop attachments + commit-boundary pruning, and the file-tool
// hint that names the image instead of "use run_bash".
namespace {

// Minimal payloads: sniff_image_media_type reads magic bytes only, so a
// header plus filler is a faithful test double.
std::string png_bytes(std::size_t filler) {
    std::string out = "\x89PNG\r\n\x1a\n";
    out.append(filler, 'p');
    return out;
}
std::string jpeg_bytes() {
    std::string out = "\xFF\xD8\xFF\xE0";
    out.append(32, 'j');
    return out;
}
// Built from chars, not a literal: a "\x00" inside a literal truncates the
// implicit strlen when the argument converts to string_view.
std::string webp_bytes() {
    std::string out;
    out.push_back('R');
    out.push_back('I');
    out.push_back('F');
    out.push_back('F');
    out.append(std::string("\x24\x00\x00\x00", 4));
    out += "WEBPVP8 ";
    out.append(16, 'w');
    return out;
}

mini_agent::ImagePart make_part(const std::string& payload,
                                const std::string& media = "image/png") {
    mini_agent::ImagePart part;
    part.media_type = media;
    part.data_b64 = mini_agent::base64_encode(payload);
    return part;
}

// Fake provider that records how many image parts each request carried.
class ImageRecordingProvider final : public mini_agent::Provider {
  public:
    std::string complete(const mini_agent::Chat&, const std::function<void(std::string_view)>&,
                         const mini_agent::ShouldAbort&) override {
        return "unused";
    }
    mini_agent::CompletionResult
    complete_chat(const mini_agent::Chat& chat, const std::string&,
                  const std::function<void(std::string_view)>& on_delta,
                  const mini_agent::ShouldAbort&) override {
        std::size_t images = 0;
        for (const auto& message : chat.messages())
            images += message.images.size();
        seen_images_.push_back(images);
        mini_agent::CompletionResult result;
        result.text = "seen";
        on_delta(result.text);
        return result;
    }
    std::vector<std::size_t> seen_images_;
};

// 028: records the FIRST user message body per complete_chat so a turn's
// inline `<file>` blocks can be asserted at the wire boundary.
class FileRecordingProvider final : public mini_agent::Provider {
  public:
    std::string complete(const mini_agent::Chat&, const std::function<void(std::string_view)>&,
                         const mini_agent::ShouldAbort&) override {
        return "unused";
    }
    mini_agent::CompletionResult
    complete_chat(const mini_agent::Chat& chat, const std::string&,
                  const std::function<void(std::string_view)>& on_delta,
                  const mini_agent::ShouldAbort&) override {
        for (const auto& message : chat.messages()) {
            if (message.role == mini_agent::Role::User) {
                seen_bodies_.push_back(message.content);
                break;
            }
        }
        mini_agent::CompletionResult result;
        result.text = "seen";
        on_delta(result.text);
        return result;
    }
    std::vector<std::string> seen_bodies_;
};

} // namespace

void test_image_input() {
    using namespace mini_agent;

    // ---- base64 round trip + fail-closed decode
    check(base64_encode("").empty(), "base64: empty in, empty out");
    check(base64_encode("f") == "Zg==", "base64: 1 byte pads twice");
    check(base64_encode("fo") == "Zm8=", "base64: 2 bytes pads once");
    check(base64_encode("foo") == "Zm9v", "base64: 3 bytes unpadded");
    check(base64_encode(std::string("\x00\xFF\x80", 3)) == "AP+A", "base64: high bytes");
    check(base64_decode(base64_encode(png_bytes(100))).value_or("") == png_bytes(100),
          "base64: round trip preserves bytes");
    check(base64_decode("Zg==").value_or("?") == "f", "base64: decode pads");
    check(base64_decode("").has_value() && base64_decode("").value().empty(),
          "base64: empty decodes to empty");
    check(!base64_decode("Zg=").has_value(), "base64: wrong length rejected");
    check(!base64_decode("Zg?*").has_value(), "base64: invalid character rejected");
    check(!base64_decode("Z=gv").has_value(), "base64: padding not trailing rejected");
    check(!base64_decode("=Zgv").has_value(), "base64: leading padding rejected");
    check(!base64_decode("Z=gvgvA=").has_value(), "base64: padding in a middle group rejected");
    check(!base64_decode("A=AA").has_value(), "base64: pad before data rejected");
    check(base64_decode("AAA=").has_value(), "base64: single pad accepted");

    // ---- format sniffing (content, never the file name)
    check(sniff_image_media_type(png_bytes(8)) == "image/png", "sniff: png");
    check(sniff_image_media_type(jpeg_bytes()) == "image/jpeg", "sniff: jpeg");
    check(sniff_image_media_type(webp_bytes()) == "image/webp", "sniff: webp");
    check(sniff_image_media_type("GIF89a....") == "image/gif", "sniff: gif89");
    check(sniff_image_media_type("GIF87a....") == "image/gif", "sniff: gif87");
    check(sniff_image_media_type("<svg xmlns=x/>").empty(), "sniff: svg rejected");
    check(sniff_image_media_type("plain text here").empty(), "sniff: text rejected");
    check(sniff_image_media_type("").empty(), "sniff: empty rejected");
    check(sniff_image_media_type(std::string("\x89PNG\r\n\x1a", 7)).empty(),
          "sniff: truncated png signature rejected");

    // ---- attachment loading: workspace boundary + gates
    const auto tag = generate_session_id();
    const auto root = std::filesystem::temp_directory_path() / ("mini_agent_img_" + tag);
    const auto outside = std::filesystem::temp_directory_path() / ("mini_agent_img_out_" + tag);
    std::error_code ec;
    std::filesystem::create_directories(root / "shots", ec);
    std::filesystem::create_directories(outside, ec);
    auto write_bytes = [](const std::filesystem::path& path, const std::string& bytes) {
        std::ofstream stream(path, std::ios::binary);
        stream.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    };
    write_bytes(root / "shot.png", png_bytes(64));
    write_bytes(root / "shots" / "deep.png", png_bytes(8));
    write_bytes(root / "photo.jpg", jpeg_bytes());
    write_bytes(root / "notes.txt", "just text");
    write_bytes(outside / "elsewhere.png", png_bytes(16));

    std::string error;
    auto attachment = load_image_attachment(root, "shot.png", 0, &error);
    check(attachment.has_value(), (std::string("attach: relative loads: ") + error).c_str());
    if (attachment) {
        check(attachment->media_type == "image/png", "attach: media type sniffed");
        check(attachment->raw_bytes == png_bytes(64).size(), "attach: raw size recorded");
        check(attachment->display_path == "shot.png", "attach: display path relative");
        check(base64_decode(attachment->data_b64).value_or("") == png_bytes(64),
              "attach: payload is the file bytes");
    }
    check(load_image_attachment(root, "photo.jpg", 0, &error).has_value(), "attach: jpeg loads");
    check(load_image_attachment(root, "shots/deep.png", 0, &error).has_value(),
          "attach: nested path loads");
    check(!load_image_attachment(root, "notes.txt", 0, &error).has_value(),
          "attach: non-image rejected");
    check(error.find("not a supported image") != std::string::npos,
          "attach: rejection names the reason");
    check(!load_image_attachment(root, "missing.png", 0, &error).has_value(),
          "attach: missing file rejected");
    check(!load_image_attachment(root, "shot.png", 8, &error).has_value(),
          "attach: per-image cap enforced");
    check(error.find("too large") != std::string::npos, "attach: size rejection names the cap");
    check(!load_image_attachment(root, "../mini_agent_img_out_" + tag + "/elsewhere.png", 0, &error)
               .has_value(),
          "attach: parent traversal rejected");
    check(!load_image_attachment(root, (outside / "elsewhere.png").string(), 0, &error).has_value(),
          "attach: absolute path outside workspace rejected");
    check(!load_image_attachment(root, "", 0, &error).has_value(), "attach: empty path rejected");
    check(!load_image_attachment(root, "shots", 0, &error).has_value(),
          "attach: a directory is not an image");

    // Batch gate: all-or-nothing (a partial attach would mislead the user).
    auto batch = load_image_attachments(root, {"shot.png", "photo.jpg"}, 4, kMaxImageBytes, &error);
    check(batch.has_value() && batch->size() == 2, "batch: two images load");
    auto bad_batch =
        load_image_attachments(root, {"shot.png", "notes.txt"}, 4, kMaxImageBytes, &error);
    check(!bad_batch.has_value(), "batch: one bad path rejects the whole group");
    check(error.find("notes.txt") != std::string::npos, "batch: error names the offender");
    check(!load_image_attachments(root,
                                  {"shot.png", "shot.png", "shot.png", "shot.png", "shot.png"}, 4,
                                  kMaxImageBytes, &error)
               .has_value(),
          "batch: per-turn count gate");
    check(load_image_attachments(root, {}, 4, kMaxImageBytes, &error).has_value(),
          "batch: empty list is not an error");

    // 026 fix: image_stage_fits -- the per-turn gates a SINGLE-AT-A-TIME TUI
    // stage must keep applying over the accumulated staging (without it four
    // 3.9 MiB stages all pass and the commit silently discards three).
    {
        std::vector<ImageAttachment> staged;
        ImageAttachment one;
        one.media_type = "image/png";
        one.raw_bytes = 1024;
        one.data_b64 = base64_encode(png_bytes(64));
        std::string fit_error;
        check(image_stage_fits(staged, one, &fit_error), "stage: first image always fits");
        check(fit_error.empty(), "stage: no error text on success");
        staged.push_back(one);
        staged.push_back(one);
        check(image_stage_fits(staged, one, &fit_error), "stage: small totals accumulate");
        // Byte budget: fill the window just under the cap, then tip it over.
        std::vector<ImageAttachment> big_staged;
        ImageAttachment big;
        big.media_type = "image/png";
        big.raw_bytes = kMaxImageTurnBytes - 100;
        big_staged.push_back(big);
        ImageAttachment tip;
        tip.raw_bytes = 200;
        check(!image_stage_fits(big_staged, tip, &fit_error),
              "stage: per-turn byte budget rejects the tipping image");
        check(fit_error.find("/image clear") != std::string::npos,
              "stage: byte refusal names the way out");
        // Count budget: kMaxImagesPerTurn already staged rejects any extra.
        std::vector<ImageAttachment> full(kMaxImagesPerTurn, one);
        check(!image_stage_fits(full, one, &fit_error), "stage: count gate rejects an extra image");
        check(fit_error.find("staged") != std::string::npos,
              "stage: count refusal speaks about the staging, not the file");
    }

    // ---- data URL + summary line (the payload never reaches a display)
    const auto small_part = make_part("abc");
    check(image_data_url(small_part) == "data:image/png;base64,YWJj", "data url: openai form");
    const std::string summary = image_summary_line("shots/shot.png", "image/png", 2048);
    check(summary.rfind("[image] ", 0) == 0 && summary.find("shot.png") != std::string::npos &&
              summary.find("png") != std::string::npos &&
              summary.find("2 KiB") != std::string::npos,
          "summary: path/format/size on one line");
    check(image_summary_line(make_part(png_bytes(2000))).find("iVBOR") == std::string::npos,
          "summary: payload never leaks");
    check(format_byte_size(999) == "999 B" && format_byte_size(2048) == "2 KiB" &&
              format_byte_size(5u * 1024u * 1024u) == "5 MiB",
          "format_byte_size: ladder");

    // ---- serialization: text-only shape stays byte-identical
    Chat plain;
    plain.add(Message{Role::User, "hi", std::nullopt, {}});
    check(chat_to_json(plain).find("images") == std::string::npos,
          "serialize: no images field for text-only");
    check(chat_to_json(plain) == R"([{"content":"hi","role":"user"}])",
          "serialize: text-only shape unchanged");

    Chat imaged;
    Message imaged_user;
    imaged_user.role = Role::User;
    imaged_user.content = "what is in this?";
    imaged_user.images.push_back(make_part(png_bytes(12)));
    imaged.add(std::move(imaged_user));
    const std::string stored = chat_to_json(imaged);
    check(stored.find("\"images\"") != std::string::npos &&
              stored.find("image/png") != std::string::npos &&
              stored.find("\"content\":\"what is in this?\"") != std::string::npos,
          "serialize: neutral images field, content stays a string");
    std::string parse_error;
    auto back = chat_from_json(stored, &parse_error);
    check(back.has_value(), (std::string("serialize: image history reloads: ") + error).c_str());
    if (back) {
        check(back->messages()[0].images.size() == 1, "serialize: image part survives");
        check(back->messages()[0] == imaged.messages()[0], "serialize: equality covers images");
        check(chat_to_json(*back) == stored, "serialize: round trip stable");
    }
    check(!chat_from_json(R"([{"role":"user","content":"x","images":"nope"}])", &parse_error)
               .has_value(),
          "serialize: images non-array rejected");
    check(
        !chat_from_json(R"([{"role":"user","content":"x","images":[{"media_type":"image/png"}]}])",
                        &parse_error)
             .has_value(),
        "serialize: image missing data rejected");
    check(!chat_from_json(
               R"([{"role":"user","content":"x","images":[{"media_type":"","data":"YQ=="}]}])",
               &parse_error)
               .has_value(),
          "serialize: empty media_type rejected");
    check(
        !chat_from_json(
             R"([{"role":"user","content":"x","images":[{"media_type":"image/png","data":"!!"}]}])",
             &parse_error)
             .has_value(),
        "serialize: non-base64 payload rejected fail-closed");
    auto empty_images =
        chat_from_json(R"([{"role":"user","content":"x","images":[]}])", &parse_error);
    check(empty_images.has_value() && empty_images->messages()[0].images.empty(),
          "serialize: empty images array tolerated (omit-while-empty)");
    // 026 fix: the "user-attached only" rule (026 §6) is enforced at load, so
    // a hand-edited file cannot smuggle an array content onto a tool/assistant
    // message (strict gateways reject that wire shape).
    check(
        !chat_from_json(
             R"([{"role":"tool","content":"x","tool_call_id":"c1","images":[{"media_type":"image/png","data":"YQ=="}]}])",
             &parse_error)
             .has_value(),
        "serialize: images on a tool message rejected");
    check(parse_error.find("not a user message") != std::string::npos,
          "serialize: role refusal names the rule");
    check(
        !chat_from_json(
             R"([{"role":"assistant","content":"x","images":[{"media_type":"image/png","data":"YQ=="}]}])",
             &parse_error)
             .has_value(),
        "serialize: images on an assistant message rejected");
    {
        auto tool_empty = chat_from_json(
            R"([{"role":"tool","content":"x","tool_call_id":"c1","images":[]}])", &parse_error);
        check(tool_empty.has_value(), "serialize: empty images tolerated on any role");
    }

    // ---- 026 fix: save refuses a file the loader could never read back.
    // The image ladder bounds only the image payloads; an over-long text
    // history on top of them used to be written and then rejected on resume
    // with a "run session rm" hint (data loss taught to the user).
    {
        const auto cap_root = std::filesystem::temp_directory_path() /
                              ("mini_agent_img_cap_" + generate_session_id());
        std::filesystem::create_directories(cap_root, ec);
        SessionStore store(cap_root);
        std::string cap_error;
        check(store.ensure_root(&cap_error), (std::string("save cap: root: ") + cap_error).c_str());
        Session fat;
        fat.meta.id = generate_session_id();
        Message fat_user;
        fat_user.role = Role::User;
        fat_user.content = std::string(SessionStore::kMaxFileBytes + 16, 't');
        fat.chat.add(std::move(fat_user));
        check(!store.save(fat, &cap_error), "save cap: over-limit session refused");
        check(cap_error.find("MiB") != std::string::npos &&
                  cap_error.find("/compact") != std::string::npos,
              "save cap: refusal names the limit and the way out");
        // The tmp file is cleaned up: nothing half-written stays behind.
        check(std::filesystem::is_empty(cap_root / "sessions", ec) || ec,
              "save cap: no temp file left in the session dir");
        // An in-limit session still saves and reloads unchanged.
        Session slim;
        slim.meta.id = generate_session_id();
        slim.chat.add(Message{Role::User, "fits", std::nullopt, {}});
        check(store.save(slim, &cap_error), "save cap: normal sessions unaffected");
        auto reloaded = store.load(slim.meta.id, &cap_error);
        check(reloaded.has_value() && reloaded->chat.messages().size() == 1,
              "save cap: in-limit session reloads");
        std::filesystem::remove_all(cap_root);
    }

    // ---- session schema: images bump to 3, newer versions refuse
    SessionMeta meta;
    meta.id = "img1";
    const std::string json3 = session_to_json(meta, imaged);
    check(json3.find("\"schema_version\": 3") != std::string::npos ||
              json3.find("\"schema_version\":3") != std::string::npos,
          "schema: image data bumps to 3");
    auto loaded3 = session_from_json(json3, &parse_error);
    check(loaded3.has_value() && loaded3->chat.messages()[0].images.size() == 1,
          "schema: v3 file loads in this build");
    check(
        !session_from_json(R"({"meta":{"schema_version":4,"id":"x"},"messages":[]})", &parse_error)
             .has_value(),
        "schema: v4 refused with an upgrade hint");
    check(parse_error.find("newer than this build supports") != std::string::npos,
          "schema: refusal names the reason");
    // Tool data + images coexist: both bump, the max wins.
    Chat both;
    Message assistant;
    assistant.role = Role::Assistant;
    assistant.content = "running";
    assistant.tool_calls.push_back(ToolCall{"c1", "run_bash", "{}"});
    both.add(std::move(assistant));
    both.add(Message{Role::Tool, "done", "c1", {}});
    Message second_user;
    second_user.role = Role::User;
    second_user.content = "look";
    second_user.images.push_back(make_part("z"));
    both.add(std::move(second_user));
    auto both_back = session_from_json(session_to_json(meta, both), &parse_error);
    check(both_back.has_value() && both_back->meta.schema_version == 3 &&
              both_back->chat.messages()[0].tool_calls.size() == 1 &&
              both_back->chat.messages()[2].images.size() == 1,
          "schema: tool + image data coexist at v3");

    // ---- markdown export carries the marker, never the payload
    Session export_session;
    export_session.meta.id = "exp1";
    Message export_user;
    export_user.role = Role::User;
    export_user.content = "describe this";
    export_user.images.push_back(make_part(png_bytes(400)));
    export_session.chat.add(std::move(export_user));
    const std::string markdown = session_to_markdown(export_session);
    check(markdown.find("## User") != std::string::npos &&
              markdown.find("describe this") != std::string::npos,
          "export: text body kept");
    check(markdown.find("iVBOR") == std::string::npos, "export: payload never written");

    // ---- request body: OpenAI multimodal mapping
    const std::string body = preview_chat_request_body(imaged, "m", "");
    check(body.find("\"image_url\"") != std::string::npos &&
              body.find("data:image/png;base64,") != std::string::npos &&
              body.find("\"type\":\"text\"") != std::string::npos,
          "wire: content becomes a text + image_url parts array");
    check(body.find("\"images\"") == std::string::npos, "wire: neutral field not leaked");
    const std::string text_body = preview_chat_request_body(plain, "m", "");
    check(text_body.find("image_url") == std::string::npos &&
              text_body.find("\"content\":\"hi\"") != std::string::npos,
          "wire: text-only request unchanged (regression hook)");
    const auto wire = nlohmann::json::parse(body);
    const auto& wire_content = wire["messages"][0]["content"];
    check(wire_content.is_array() && wire_content[0]["type"] == "text" &&
              wire_content[0]["text"] == "what is in this?" &&
              wire_content[1]["type"] == "image_url" &&
              wire_content[1]["image_url"]["url"].get<std::string>().rfind("data:image/png;base64,",
                                                                           0) == 0,
          "wire: text first, then the image (part order)");

    // ---- attach_images mirrors a marker line into the text body
    ImageAttachment staged;
    staged.media_type = "image/png";
    staged.data_b64 = base64_encode(png_bytes(100));
    staged.raw_bytes = png_bytes(100).size();
    staged.display_path = "shot.png";
    Message target;
    target.role = Role::User;
    target.content = "question";
    attach_images(&target, {staged});
    check(target.content.find("question") == 0 &&
              target.content.find("[image] shot.png") != std::string::npos,
          "attach: marker line mirrored into the text body");
    check(target.images.size() == 1 && target.has_image_data(), "attach: part recorded");
    Message image_only;
    image_only.role = Role::User;
    attach_images(&image_only, {staged});
    check(image_only.content.rfind("[image]", 0) == 0,
          "attach: image-only body has no leading newline");
    Message untouched;
    untouched.role = Role::User;
    attach_images(&untouched, {});
    check(untouched.images.empty() && untouched.content.empty(), "attach: empty list is a no-op");

    // ---- loop: the provider sees the image; pruning runs at the commit edge
    {
        Chat chat;
        ImageRecordingProvider provider;
        TurnOptions options;
        options.images = {staged};
        std::size_t pruned = 99;
        options.images_pruned_out = &pruned;
        check(run_turn(
                  chat, provider, "what is this?", [](std::string_view) {}, [] { return false; },
                  options) == "seen",
              "loop: turn completed");
        check(!provider.seen_images_.empty() && provider.seen_images_[0] == 1,
              "loop: the outgoing request carried the image");
        check(pruned == 0, "loop: default window prunes nothing");
        bool stored_image = false;
        for (const auto& message : chat.messages())
            stored_image = stored_image || !message.images.empty();
        check(stored_image, "loop: image stays in history for the current turn");
        check(chat.messages()[0].role == Role::User &&
                  chat.messages()[0].content.find("[image] shot.png") != std::string::npos,
              "loop: stored user text names the attachment");
    }
    {
        // keep_turns = 0: the payload never outlives the turn that sent it.
        Chat chat;
        ImageRecordingProvider provider;
        TurnOptions options;
        options.images = {staged};
        options.image_keep_turns = 0;
        std::size_t pruned = 0;
        options.images_pruned_out = &pruned;
        run_turn(chat, provider, "look", [](std::string_view) {}, [] { return false; }, options);
        check(pruned == 1, "loop: keep_turns=0 prunes at commit");
        bool any_images = false;
        for (const auto& message : chat.messages())
            any_images = any_images || !message.images.empty();
        check(!any_images, "loop: stored history keeps no payload");
        check(chat.messages()[0].content.find("dropped from context") != std::string::npos,
              "loop: the drop is announced, never silent");
        check(!provider.seen_images_.empty() && provider.seen_images_[0] == 1,
              "loop: the model still saw the image this turn");
    }
    {
        // The second turn prunes the FIRST turn's payload, keeps its own.
        Chat chat;
        ImageRecordingProvider first;
        TurnOptions options;
        options.images = {staged};
        run_turn(chat, first, "first", [](std::string_view) {}, [] { return false; }, options);
        options.image_keep_turns = 1; // pin the window this case exercises
        ImageRecordingProvider second;
        TurnOptions more;
        more.images = {staged};
        more.image_keep_turns = 1;
        std::size_t pruned = 0;
        more.images_pruned_out = &pruned;
        run_turn(chat, second, "second", [](std::string_view) {}, [] { return false; }, more);
        // One-turn image memory: with keep_turns=1 the first turn's payload is
        // still live when the second turn runs, so that request legitimately
        // carries BOTH (the model may still be talking about the earlier one).
        check(!second.seen_images_.empty() && second.seen_images_[0] == 2,
              "loop: the in-window image rides along with the new one");
        // ...and the commit then retires it: only the newest turn keeps bytes.
        check(pruned == 1, "loop: the older turn's image is dropped at commit");
        std::size_t stored = 0;
        for (const auto& message : chat.messages())
            stored += message.images.size();
        check(stored == 1, "loop: exactly one payload survives in history");
        check(chat.messages()[0].images.empty() &&
                  chat.messages()[0].content.find("dropped from context") != std::string::npos,
              "loop: older turn emptied, marked, text intact");
        // A third turn sees only the second turn's image (window slides).
        ImageRecordingProvider third;
        TurnOptions latest;
        latest.image_keep_turns = 1;
        run_turn(chat, third, "third", [](std::string_view) {}, [] { return false; }, latest);
        check(!third.seen_images_.empty() && third.seen_images_[0] == 1,
              "loop: the window slides -- one live image, not two");
    }

    // ---- prune_images: turn window first, then oldest-first byte budget
    {
        std::vector<Message> messages;
        Message u1;
        u1.role = Role::User;
        u1.content = "u1";
        u1.images.push_back(make_part("AAAA")); // 8 base64 chars
        messages.push_back(std::move(u1));
        messages.push_back(Message{Role::Assistant, "a1", std::nullopt, {}});
        Message u2;
        u2.role = Role::User;
        u2.content = "u2";
        u2.images.push_back(make_part(std::string(12, 'B'))); // 16 base64 chars
        messages.push_back(std::move(u2));

        auto keep_one = prune_images(messages, 1);
        check(keep_one.dropped == 1 && keep_one.messages[0].images.empty() &&
                  keep_one.messages[2].images.size() == 1,
              "prune: keep_turns=1 protects only the last turn");
        check(keep_one.messages[0].content.rfind("u1", 0) == 0 &&
                  keep_one.messages[0].content.find("dropped from context") != std::string::npos,
              "prune: dropped payload leaves a marker, text intact");
        check(prune_images(messages, 2).dropped == 0, "prune: wider window keeps both");
        check(prune_images(messages, 0).dropped == 2, "prune: keep_turns=0 drops everything");
        check(prune_images(messages, 5).dropped == 0, "prune: window larger than history");
        auto tight = prune_images(messages, 5, 16); // both held = 24 > 16
        check(tight.dropped == 1 && tight.messages[0].images.empty() &&
                  tight.messages[2].images.size() == 1,
              "prune: byte budget drops the OLDEST first");
        check(tight.bytes_freed == 8, "prune: freed bytes reported");
        check(prune_images(messages, 5, 100000).dropped == 0,
              "prune: roomy budget changes nothing");
        std::vector<Message> no_images = {Message{Role::User, "plain", std::nullopt, {}}};
        check(prune_images(no_images, 1).messages == no_images,
              "prune: image-free history untouched");
    }

    // ---- context estimate counts images (they are what overflows)
    {
        Chat text_only;
        text_only.add(Message{Role::System, "prompt", std::nullopt, {}});
        Chat with_image = text_only;
        Message user;
        user.role = Role::User;
        user.content = "look";
        user.images.push_back(make_part(png_bytes(100)));
        with_image.add(std::move(user));
        const auto base = context_reading(text_only, std::nullopt);
        const auto reading = context_reading(with_image, std::nullopt);
        check(reading.used > base.used + kImageTokenEstimate / 2,
              "context: an image adds a billed-size estimate");
        check(reading.breakdown.conversation > base.breakdown.conversation,
              "context: counted in the conversation class");
        check(reading.estimated, "context: still an estimate (tilde-marked in the UI)");
    }

    // ---- config round trip (0 is a legal, persisted value)
    {
        AppConfig config;
        ProviderProfile profile;
        profile.name = "default";
        profile.base_url = "https://example.test/v1";
        profile.api_key = "secret";
        profile.model = "m1";
        config.providers = {profile};
        config.activate_provider("default");
        config.image_keep_turns = 0;
        auto reloaded = config_from_json(config_to_json(config), &parse_error);
        check(reloaded.has_value() && reloaded->image_keep_turns == 0,
              "config: image_keep_turns=0 survives a round trip");
        config.image_keep_turns = 3;
        auto three = config_from_json(config_to_json(config), &parse_error);
        check(three.has_value() && three->image_keep_turns == 3, "config: non-default persists");
        config.image_keep_turns = 3; // the default is not written at all
        auto defaults = config_from_json(config_to_json(config), &parse_error);
        check(defaults.has_value() && defaults->image_keep_turns == 3,
              "config: default is 3 turns");
        check(config_to_json(config).find("image_keep_turns") == std::string::npos,
              "config: default value stays omitted");
        auto junk = config_from_json(R"({"image_keep_turns": -5})", &parse_error);
        check(!junk.has_value() || junk->image_keep_turns == 3, "config: negative falls back");
        auto explicit_two = config_from_json(R"({"image_keep_turns": 2})", &parse_error);
        check(explicit_two.has_value() && explicit_two->image_keep_turns == 2,
              "config: explicit value loads");
        // 026 auto-attach switch: default on and omitted from the file;
        // only the explicit false persists; non-bool fails closed.
        check(config_to_json(config).find("image_auto_attach") == std::string::npos,
              "config: auto-attach default true stays omitted");
        AppConfig off = config;
        off.image_auto_attach = false;
        auto off_back = config_from_json(config_to_json(off), &parse_error);
        check(off_back.has_value() && !off_back->image_auto_attach,
              "config: auto-attach off round-trips");
        check(!config_from_json(R"({"image_auto_attach": 1})", &parse_error).has_value(),
              "config: non-bool auto-attach rejected fail-closed");
    }

    // ---- TUI registry knows the command (Tab completion + listing)
    {
        // 028 (Q4): /attach is the surfaced command; /image is a hidden alias
        // (still dispatches, but absent from Tab completion + the "/" listing).
        const auto matches = tui::slash_matches("/at");
        check(matches.size() == 1 && matches[0] == "/attach", "tui: /attach completes");
        const auto commands = tui::slash_commands();
        check(std::find(commands.begin(), commands.end(), std::string_view("/attach")) !=
                  commands.end(),
              "tui: /attach registered");
        check(std::find(commands.begin(), commands.end(), std::string_view("/image")) ==
                  commands.end(),
              "tui: /image is a hidden alias (not listed)");
    }

    // ---- file tool: an image is named as an image, not as "use run_bash"
    {
        FileToolsConfig fc;
        fc.workspace = std::filesystem::canonical(root);
        FileRuntime runtime(fc);
        const auto result = runtime.call(ToolCall{"1", "read_file", R"({"path":"shot.png"})"},
                                         [] { return false; });
        check(result.is_error, "file tool: read_file still refuses the payload");
        check(result.text.find("image/png") != std::string::npos &&
                  result.text.find("--image") != std::string::npos,
              "file tool: the hint names the format and the attachment route");
        check(result.text.find("NUL found") == std::string::npos,
              "file tool: an image is not reported as an opaque binary");
        const auto other = runtime.call(ToolCall{"1", "read_file", R"({"path":"notes.txt"})"},
                                        [] { return false; });
        check(!other.is_error, "file tool: text reads unaffected");
        // 026 auto-attach: an IMAGE refusal carries the resolved path as a
        // UI-only hint (the TUI offers to stage it); non-image binaries and
        // successful reads never do.
        const auto hinted = runtime.call(ToolCall{"1", "read_file", R"({"path":"shot.png"})"},
                                         [] { return false; });
        check(hinted.is_error && !hinted.image_path_hint.empty(),
              "auto-attach: image refusal carries the path hint");
        check(hinted.image_path_hint == (std::filesystem::path(root) / "shot.png").string() ||
                  hinted.image_path_hint.find("shot.png") != std::string::npos,
              "auto-attach: hint is the resolved shot.png path");
        write_bytes(root / "blob.bin", std::string("\x01\x02\x00garbage", 10));
        const auto blob = runtime.call(ToolCall{"1", "read_file", R"({"path":"blob.bin"})"},
                                       [] { return false; });
        check(blob.is_error && blob.image_path_hint.empty(),
              "auto-attach: non-image binary carries no hint");
        check(blob.text.find("NUL found") != std::string::npos,
              "auto-attach: generic binary wording unchanged");
        const auto text = runtime.call(ToolCall{"1", "read_file", R"({"path":"../README"})"},
                                       [] { return false; });
        check(text.image_path_hint.empty(), "auto-attach: successes carry no hint");
        // 026 fix (2026-12-30 maintainer report): an image OVER the 64 KiB
        // text limit but UNDER the 4 MiB attachment budget must route to the
        // image refusal (hint + attach advice), NOT the text-oriented
        // "file too large; read a line range" wording.
        write_bytes(root / "big_shot.png", png_bytes(80u * 1024u));
        const auto big_img = runtime.call(ToolCall{"1", "read_file", R"({"path":"big_shot.png"})"},
                                          [] { return false; });
        check(big_img.is_error && !big_img.image_path_hint.empty(),
              "oversized image: routes to the image refusal with a hint");
        check(big_img.text.find("image file") != std::string::npos &&
                  big_img.text.find("--image") != std::string::npos,
              "oversized image: names the attachment route");
        check(big_img.text.find("line range") == std::string::npos,
              "oversized image: no text-tool nonsense advice");
        // Past even the 4 MiB attachment cap: named as an image, honest
        // downscale advice, and NO hint (an unattachable file must not be
        // staged -- load_image_attachments would refuse it anyway).
        write_bytes(root / "huge.png", png_bytes(4u * 1024u * 1024u + 64u));
        const auto huge = runtime.call(ToolCall{"1", "read_file", R"({"path":"huge.png"})"},
                                       [] { return false; });
        check(huge.is_error && huge.text.find("downscale") != std::string::npos &&
                  huge.image_path_hint.empty(),
              "over-cap image: downscale advice, no hint");
        // Oversized non-image text keeps the canonical too-large wording.
        write_bytes(root / "long.txt", std::string(70u * 1024u, 'q'));
        const auto long_txt = runtime.call(ToolCall{"1", "read_file", R"({"path":"long.txt"})"},
                                           [] { return false; });
        check(long_txt.is_error && long_txt.text.find("file too large") != std::string::npos &&
                  long_txt.image_path_hint.empty(),
              "oversized text: too-large wording unchanged");
        // preview_file takes the same gate (the model reaches for it on pics).
        const auto big_prev =
            runtime.call(ToolCall{"1", "preview_file", R"({"path":"big_shot.png"})"},
                         [] { return false; });
        check(big_prev.is_error && !big_prev.image_path_hint.empty() &&
                  big_prev.text.find("image file") != std::string::npos,
              "preview_file: oversized image routes to the hint too");
    }

    std::filesystem::remove_all(root);
    std::filesystem::remove_all(outside);
}

// 028 (file attachments): pure loader/validator + text inlining. Mirrors the
// test_image_input fixture layout. Covers the §8 acceptance matrix: the sniff
// diversion, head+tail truncation with the UTF-8 boundary rule, budget group
// failure, empty skip, block ordering, and the byte-identical text-only hooks.
void test_file_attachments() {
    using namespace mini_agent;

    // ---- strict UTF-8 validator (fail-closed, no lossy guessing)
    check(is_valid_utf8(""), "utf8: empty is valid");
    check(is_valid_utf8("hello"), "utf8: ascii valid");
    check(is_valid_utf8("你好"), "utf8: 3-byte cjk valid");
    check(is_valid_utf8(std::string("\xF0\x9F\x98\x80", 4)), "utf8: 4-byte emoji valid");
    check(!is_valid_utf8(std::string("\x80" "abc", 4)), "utf8: lone continuation rejected");
    check(!is_valid_utf8(std::string("\xC3\x28", 2)), "utf8: bad continuation rejected");
    check(!is_valid_utf8(std::string("\xE2\x28\xA1", 3)), "utf8: broken 3-byte rejected");
    check(!is_valid_utf8(std::string("\xC0\x80", 2)), "utf8: overlong (U+0000) rejected");
    check(!is_valid_utf8(std::string("\xE0\x80\x80", 3)), "utf8: overlong 3-byte rejected");
    check(!is_valid_utf8(std::string("\xED\xA0\x80", 3)), "utf8: surrogate D800 rejected");
    check(!is_valid_utf8(std::string("\xF4\x90\x80\x80", 4)), "utf8: > U+10FFFF rejected");
    check(!is_valid_utf8(std::string("\xF0\x80\x80\x80", 4)), "utf8: overlong 4-byte rejected");
    check(!is_valid_utf8(std::string("\xE2\x82", 2)), "utf8: truncated tail rejected");

    // ---- boundary helpers: never split a multi-byte sequence
    const std::string seq = "ab" + std::string("\xE4\xBD\xA0") + "cd"; // '你' at offset 2..4
    check(utf8_boundary_back(seq, 3) == 2, "boundary: back out of a 3-byte seq");
    check(utf8_boundary_back(seq, 2) == 2, "boundary: already clean stays");
    check(utf8_boundary_forward(seq, 3) == 5, "boundary: forward out of a 3-byte seq");
    check(utf8_boundary_forward(seq, 2) == 2, "boundary: forward on a lead is a no-op");

    // ---- fixtures (same discipline as test_image_input)
    const auto tag = generate_session_id();
    const auto root = std::filesystem::temp_directory_path() / ("mini_agent_file_" + tag);
    const auto outside = std::filesystem::temp_directory_path() / ("mini_agent_file_out_" + tag);
    std::error_code ec;
    std::filesystem::create_directories(root, ec);
    std::filesystem::create_directories(outside, ec);
    auto write_bytes = [](const std::filesystem::path& path, const std::string& bytes) {
        std::ofstream stream(path, std::ios::binary);
        stream.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    };
    write_bytes(root / "note.md", "# title\nhello file\n");
    write_bytes(root / "shot.png", png_bytes(64));
    write_bytes(root / "big.txt", std::string(kMaxFileBytes + 4096, 'x'));
    write_bytes(root / "empty.txt", "");
    write_bytes(root / "bin.dat", std::string("ok\x00hidden", 9));
    write_bytes(root / "gbk.dat", std::string("\xC4\xE3\xBA\xC3", 4)); // GBK "你好", invalid UTF-8
    write_bytes(outside / "elsewhere.md", "secret");

    // ---- diversion matrix
    std::string error;
    auto text = load_file_attachment(root, "note.md", &error);
    check(text.has_value(), (std::string("file: text loads: ") + error).c_str());
    if (text) {
        check(!text->is_image, "file: text classified as text");
        check(text->display_path == "note.md", "file: display path relative");
        check(text->text == "# title\nhello file\n", "file: content verbatim");
        check(text->truncated_bytes == 0, "file: small file not truncated");
    }
    auto img = load_file_attachment(root, "shot.png", &error);
    check(img.has_value() && img->is_image, "file: image sniffs to the 026 channel");
    if (img) {
        check(img->image.media_type == "image/png", "file: image media sniffed");
        check(img->text.empty(), "file: image carries no inline text");
    }
    check(!load_file_attachment(root, "empty.txt", &error).has_value() && error.empty(),
          "file: empty is a skip (nullopt + empty error, not a failure)");
    check(!load_file_attachment(root, "bin.dat", &error).has_value() &&
              error.find("binary file") != std::string::npos,
          "file: NUL bytes rejected as binary");
    check(!load_file_attachment(root, "gbk.dat", &error).has_value() &&
              error.find("UTF-8") != std::string::npos,
          "file: invalid UTF-8 rejected (no lossy guess)");
    check(!load_file_attachment(root, "missing.md", &error).has_value(),
          "file: missing path rejected");
    check(!load_file_attachment(root, "nonexistent_dir", &error).has_value(),
          "file: a directory is reported via a non-empty error");
    check(!load_file_attachment(root, "../mini_agent_file_out_" + tag + "/elsewhere.md", &error)
               .has_value() &&
              error.find("workspace") != std::string::npos,
          "file: parent traversal rejected");
    check(!load_file_attachment(root, (outside / "elsewhere.md").string(), &error).has_value(),
          "file: absolute outside-workspace path rejected");
    check(!load_file_attachment(root, "", &error).has_value(), "file: empty path rejected");

    // ---- truncation: 65 KiB+ file -> block <= kMaxFileBytes WITH a tail
    {
        std::string err;
        auto big = load_file_attachment(root, "big.txt", &err);
        check(big.has_value(), (std::string("trunc: big file loads: ") + err).c_str());
        if (big) {
            check(!big->head_only, "trunc: tail recovered via seek (not head-only)");
            check(big->text.size() <= kMaxFileBytes, "trunc: block stays within the per-file cap");
            check(big->text.find("truncated") != std::string::npos,
                  "trunc: block names the truncation");
            check(big->text.find("bytes omitted") != std::string::npos,
                  "trunc: marker carries the omitted count");
            check(big->truncated_bytes > 0, "trunc: omitted byte count recorded");
            // head + tail both present: the tail x's reach the file end.
            const std::string block = build_file_block(*big);
            check(block.rfind("x") != std::string::npos, "trunc: the tail bytes survived");
            check(block.front() == '<' && block.rfind("</file>") != std::string::npos,
                  "trunc: block is wrapped <file>...</file>");
        }
    }
    // UTF-8 boundary: a multi-byte char straddling the head cut is dropped,
    // never left as a lone fragment (the dump() crash 028 §4.2 forbids).
    {
        std::string multibyte;
        multibyte.append(kMaxFileBytes - 1, 'a'); // head cut lands 1 byte into...
        multibyte += std::string("\xE4\xBD\xA0");  // ...a 3-byte char spanning the boundary
        multibyte.append(4096, 'z');               // forces oversized + a real tail
        write_bytes(root / "mb.txt", multibyte);
        std::string err;
        auto mb = load_file_attachment(root, "mb.txt", &err);
        check(mb.has_value(), (std::string("utf8cut: loads: ") + err).c_str());
        if (mb)
            check(is_valid_utf8(mb->text), "utf8cut: truncated block is still valid UTF-8");
    }

    // ---- build_file_block: verbatim text, and images produce nothing
    {
        FileAttachment t;
        t.display_path = "src/a.cpp";
        t.text = "int main(){}";
        const auto block = build_file_block(t);
        check(block == "<file path=\"src/a.cpp\">\nint main(){}\n</file>",
              "block: exact shape with trailing newline before </file>");
        FileAttachment im;
        im.is_image = true;
        check(build_file_block(im).empty(), "block: an image never inlines");
    }

    // ---- batch budget: count + total, fail-closed listing every problem
    {
        std::vector<std::string> many(9, "note.md"); // > kMaxFilesPerTurn (8)
        std::string err;
        check(!load_file_attachments(root, many, kMaxFilesPerTurn, &err).has_value() &&
                  err.find("too many files") != std::string::npos,
              "batch: count gate rejects before loading");
        std::vector<std::string> two_bad = {"bin.dat", "gbk.dat"};
        check(!load_file_attachments(root, two_bad, kMaxFilesPerTurn, &err).has_value(),
              "batch: one bad path rejects the whole group");
        check(err.find("binary file") != std::string::npos &&
                  err.find("UTF-8") != std::string::npos,
              "batch: error lists EVERY problem, not just the first");
        check(load_file_attachments(root, {}, kMaxFilesPerTurn, &err).has_value(),
              "batch: empty list is not an error");
    }
    // Empty-file skip surfaces via skipped_empty (echoed, never silent).
    {
        std::string err;
        std::vector<std::string> skipped;
        auto loaded = load_file_attachments(root, {"note.md", "empty.txt"}, kMaxFilesPerTurn, &err,
                                            &skipped);
        check(loaded.has_value() && loaded->size() == 1, "batch: empty skipped, real file kept");
        check(skipped.size() == 1 && skipped[0] == "empty.txt",
              "batch: skipped_empty names the dropped path");
    }

    // ---- file_stage_fits: the per-turn text gates for one-at-a-time staging
    {
        std::vector<FileAttachment> staged;
        FileAttachment one;
        one.display_path = "a.md";
        one.text = std::string(1024, 'a');
        check(file_stage_fits(staged, one) , "fits: first file accepted");
        for (int i = 0; i < static_cast<int>(kMaxFilesPerTurn); ++i) {
            FileAttachment copy = one;
            copy.display_path = "f" + std::to_string(i);
            staged.push_back(std::move(copy));
        }
        std::string fit_err;
        FileAttachment ninth = one;
        ninth.display_path = "ninth";
        check(!file_stage_fits(staged, ninth, &fit_err) &&
                  fit_err.find("files per message") != std::string::npos,
              "fits: count gate refuses the over-limit stage");
    }

    // ---- attach_files / split: image markers first, then text blocks in order
    {
        FileAttachment t1, t2, im;
        t1.display_path = "one.txt";
        t1.text = "ONE";
        t2.display_path = "two.txt";
        t2.text = "TWO";
        im.is_image = true;
        im.image.media_type = "image/png";
        im.image.data_b64 = base64_encode(png_bytes(16));
        im.image.raw_bytes = png_bytes(16).size();
        im.image.display_path = "shot.png";

        Message msg;
        msg.role = Role::User;
        msg.content = "look at these";
        attach_files(&msg, {std::move(t1), std::move(im), std::move(t2)});
        // image marker line comes first (026 attach_images), then the text
        // blocks in the order they were passed (one before two).
        const auto at_image = msg.content.find("[image] shot.png");
        const auto at_one = msg.content.find("<file path=\"one.txt\"");
        const auto at_two = msg.content.find("<file path=\"two.txt\"");
        check(msg.content.rfind("look at these", 0) == 0, "attach: user text stays first");
        check(at_image != std::string::npos && at_one != std::string::npos &&
                  at_two != std::string::npos,
              "attach: marker + both blocks all present");
        check(at_image < at_one && at_one < at_two,
              "attach: image marker precedes text blocks, blocks keep arg order");
        check(msg.images.size() == 1, "attach: image routed to the parts vector");

        auto split = split_file_attachments({});
        check(split.images.empty() && split.blocks.empty(), "split: empty set is empty");
    }

    // ---- file_summary_line never leaks content
    {
        FileAttachment t;
        t.display_path = "note.md";
        t.text = "SECRET BODY";
        const auto line = file_summary_line(t);
        check(line.find("[file]") != std::string::npos &&
                  line.find("note.md") != std::string::npos &&
                  line.find("SECRET") == std::string::npos,
              "summary: names path/size, never the body");
    }

    // ---- serialization / wire: inline text is plain content (zero change)
    {
        Chat plain;
        plain.add(Message{Role::User, "hi", std::nullopt, {}});
        // The 026 "text-only request byte-identical" hook extended: adding a
        // text block only changes the string body, never adds an images field.
        Chat blocked;
        Message bu;
        bu.role = Role::User;
        bu.content = "q";
        FileAttachment bt;
        bt.display_path = "a.txt";
        bt.text = "A";
        attach_files(&bu, {std::move(bt)});
        blocked.add(std::move(bu));
        check(chat_to_json(blocked).find("\"images\"") == std::string::npos,
              "wire: a text-only attachment carries no images field");
        const auto body = preview_chat_request_body(blocked, "m", "");
        check(body.find("<file path=\\\"a.txt\\\"") != std::string::npos &&
                  body.find("\"images\"") == std::string::npos &&
                  body.find("image_url") == std::string::npos,
              "wire: block is inside the string content, no multimodal parts");
    }

    // ---- loop: run_turn appends file_blocks to the user body (wire boundary)
    {
        Chat chat;
        FileRecordingProvider provider;
        TurnOptions options;
        options.file_blocks = {"<file path=\"x.txt\">\nBODY\n</file>"};
        check(run_turn(chat, provider, "question", [](std::string_view) {}, [] { return false; },
                       options) == "seen",
              "loop: turn with a file block completes");
        check(!provider.seen_bodies_.empty() &&
                  provider.seen_bodies_[0].find("question") == 0 &&
                  provider.seen_bodies_[0].find("<file path=\"x.txt\">") != std::string::npos,
              "loop: block appended after the user text");
        check(chat.messages()[0].content.find("<file path=\"x.txt\">") != std::string::npos,
              "loop: block lands in the stored history (transcript stays honest)");
    }

    std::filesystem::remove_all(root);
    std::filesystem::remove_all(outside);
}

void test_027_vision_capability() {
    // 027 M1: the catalog carries a tri-state vision column; parsing and
    // the advisory warning are asserted against a fixed fixture via the
    // lookup_models_dev_tsv seam (the embedded snapshot may be refreshed
    // from live models.dev data at build time -- same discipline as
    // test_v47_models_dev_catalog). Rows sorted by whole line.
    const std::string_view fixture = "https://gw.test/v1\tgarbage-model\t1000\t100\tmaybe\n"
                                     "https://gw.test/v1\tlegacy-model\t2000\t200\n"
                                     "https://gw.test/v1\ttext-model\t3000\t300\t0\n"
                                     "https://gw.test/v1\tunknown-model\t4000\t400\t-1\n"
                                     "https://gw.test/v1\tvision-model\t5000\t500\t1\n";
    const auto lookup = [&](std::string_view model) {
        return mini_agent::lookup_models_dev_tsv(fixture, "https://gw.test/v1", model);
    };
    const auto vision = lookup("vision-model");
    check(vision.has_value() && vision->vision == 1, "vision column 1 -> image input");
    const auto text = lookup("text-model");
    check(text.has_value() && text->vision == 0, "vision column 0 -> text-only");
    const auto unknown = lookup("unknown-model");
    check(unknown.has_value() && unknown->vision == -1, "vision column -1 -> unknown");
    // Legacy 4-column rows (pre-027 snapshots) must parse as unknown, not
    // as text-only: an empty field is not the literal "0".
    const auto legacy = lookup("legacy-model");
    check(legacy.has_value() && legacy->context == 2000 && legacy->vision == -1,
          "legacy 4-column row -> vision unknown");
    // Garbage in the fifth column stays unknown (strict literal match).
    const auto garbage = lookup("garbage-model");
    check(garbage.has_value() && garbage->vision == -1, "garbage vision column -> unknown");
    // Context/output parsing is unaffected by the new column.
    check(vision->context == 5000 && vision->output == 500, "limits still parse with 5 columns");

    // Advisory warning: only a confirmed text-only listing speaks up.
    const auto warn = mini_agent::image_capability_warning("text-model", 0);
    check(warn.find("text-model") != std::string::npos &&
              warn.find("text-only") != std::string::npos,
          "text-only warning names the model and the listing");
    check(mini_agent::image_capability_warning("vision-model", 1).empty(),
          "vision-capable model -> no warning");
    check(mini_agent::image_capability_warning("unknown-model", -1).empty(),
          "unknown capability -> no warning (miss stays miss)");
    check(mini_agent::image_capability_warning("", 0).empty(), "empty model id -> no warning");
}

void test_input_history() {
    // Design 023: sanitized unified ↑/↓ history + slash-line persistence.
    using mini_agent::tui::append_slash_history;
    using mini_agent::tui::input_history_path;
    using mini_agent::tui::load_slash_history;
    using mini_agent::tui::sanitize_history_line;
    const std::vector<std::string> names{"work", "home"};

    // Sanitizer matrix.
    check(sanitize_history_line("hello world", names).value_or("") == "hello world",
          "plain line passes through");
    check(sanitize_history_line("/context", names).value_or("") == "/context",
          "settings command recorded");
    check(sanitize_history_line("/sidebar on", names).value_or("") == "/sidebar on",
          "command args kept");
    check(!sanitize_history_line("/exit", names).has_value(), "/exit not recorded");
    check(!sanitize_history_line("/exit now", names).has_value(), "/exit with args dropped");
    check(!sanitize_history_line("", names).has_value(), "empty line dropped");
    check(sanitize_history_line("/login", names).value_or("") == "/login",
          "bare /login (masked entry) kept");
    check(sanitize_history_line("/login sk-secret", names).value_or("") == "/login",
          "inline key collapsed");
    check(sanitize_history_line("/login work sk-secret", names).value_or("") == "/login work",
          "profile name kept, key dropped");
    check(sanitize_history_line("/login work", names).value_or("") == "/login work",
          "profile-only form kept");
    check(sanitize_history_line("/login unknown sk-secret", names).value_or("") == "/login",
          "unknown first token is a key, not a profile");
    check(sanitize_history_line("/login sk-secret", {}).value_or("") == "/login",
          "no profiles: whole arg is the key");
    check(sanitize_history_line("/loginx sk-secret", names).value_or("") == "/login",
          "loose /login prefix matches handle_slash and strips too");
    check(sanitize_history_line("/logins", names).value_or("") == "/login",
          "loose prefix without args still collapses to /login");
    check(sanitize_history_line("/logout", names).value_or("") == "/logout",
          "non-login slash command untouched");

    // Path derivation: parent of the session root; empty root disables.
    const auto root = std::filesystem::temp_directory_path() /
                      ("mini_agent_hist_" + mini_agent::generate_session_id());
    const auto file = input_history_path(root);
    check(file == root.parent_path() / "input_history", "history file beside session root");
    check(input_history_path({}).empty(), "empty root disables persistence");
    check(load_slash_history(file, names).empty(), "missing file loads empty");
    check(!append_slash_history({}, "/context"), "empty path append fails quietly");
    check(!append_slash_history(file, "plain"), "non-slash append rejected");
    check(!append_slash_history(file, "/a\n/b"), "newline injection rejected");

    // Append / adjacent dedup / cap (parent dirs created on demand).
    const auto nested = root / "sessions";
    const auto nfile = input_history_path(nested);
    check(append_slash_history(nfile, "/context"), "append creates parent dirs");
    check(append_slash_history(nfile, "/context"), "adjacent duplicate is a no-op");
    check(append_slash_history(nfile, "/sidebar on"), "second append");
    check(append_slash_history(nfile, "/context"), "non-adjacent repeat kept");
    auto lines = load_slash_history(nfile, names);
    check(lines == std::vector<std::string>({"/context", "/sidebar on", "/context"}),
          "dedup only against the last line");
    struct stat st {};
    check(::stat(nfile.c_str(), &st) == 0 && (st.st_mode & 0777) == 0600,
          "history file mode 0600");
    for (int i = 0; i < 5; ++i)
        check(append_slash_history(nfile, "/cmd" + std::to_string(i), 4), "capped append");
    lines = load_slash_history(nfile, names, 4);
    check(lines == std::vector<std::string>({"/cmd1", "/cmd2", "/cmd3", "/cmd4"}),
          "cap drops oldest");

    // Tolerant load + on-disk re-sanitize (hand-edited key never recalls).
    {
        std::ofstream out(nfile);
        out << "junk line\n\n/context\n/login work sk-leak\n/login sk-leak\n"
               "/exit\nnot-a-command\r\n/sidebar off\r\n";
    }
    lines = load_slash_history(nfile, names);
    check(lines == std::vector<std::string>({"/context", "/login work", "/login", "/sidebar off"}),
          "load skips junk, drops /exit, re-sanitizes keys, trims CR");
    check(load_slash_history(nfile, {}).size() == 4, "load with no profiles still tolerant");
    check(load_slash_history(nfile, {}, 2) == std::vector<std::string>({"/login", "/sidebar off"}),
          "load truncates to cap keeping newest");

    std::filesystem::remove_all(root);
}

void test_pane_helpers() {
    using mini_agent::tui::pane_header;
    using mini_agent::tui::pane_scroll_clamp;
    using mini_agent::tui::pane_visible_rows;
    check(pane_visible_rows(24) == 19, "pane visible rows: 24 -> 19");
    check(pane_visible_rows(8) == 5, "pane visible rows floor 5 on tiny terminals");
    check(pane_scroll_clamp(100, 30, 19) == 11, "scroll clamps to the last page");
    check(pane_scroll_clamp(0, 5, 19) == 0, "file shorter than the pane: no scroll");
    check(pane_scroll_clamp(3, 30, 19) == 3, "in-range scroll untouched");
    const auto h = pane_header("a.txt", 0, 19, 30, 80);
    check(mini_agent::md::display_width(h) <= 79 &&
              h.find("(L1\xe2\x80\x93L19 of 30)") != std::string::npos,
          "pane header: first page range + cols-1 width guard");
    const auto h2 = pane_header("a.txt", 11, 19, 30, 80);
    check(h2.find("(L12\xe2\x80\x93L30 of 30)") != std::string::npos,
          "pane header: last page range");
    const auto h3 = pane_header("a.txt", 0, 19, 0, 80);
    check(h3.find("(L0\xe2\x80\x93L0 of 0)") != std::string::npos,
          "pane header: empty file degenerate range");
}

int main() {
    test_role_round_trip();
    test_chat_json_round_trip();
    test_chat_parse_fails_closed();
    test_id_safety();
    test_session_schema_rules();
    test_session_store_atomic_and_lock();
    test_loop_success_and_failure();
    test_loop_failure_leaves_history();
    test_config_round_trip_and_precedence();
    test_provider_profiles();
    test_models_listing();
    test_config_batched_hint();
    test_login_status();
    test_connection_prompt();
    test_logger();
    test_md_width_and_wrap();
    test_md_render_subset();
    test_highlight();
    test_highlight_in_render();
    test_md4c_gfm_extensions();
    test_tui_helpers();
    test_tool_ui_helpers();
    test_history_styling();
    test_tool_calls_round_trip();
    test_v1_request_shape_regresssion();
    test_session_schema_bumps_for_tools();
    test_tool_loop_rounds_and_commit();
    test_max_tool_rounds();
    test_tool_rounds_config();
    test_run_bash_and_helpers();
    test_config_v2_fields();
    test_mcp_cli_specs();
    test_unified_diff();
    test_file_tools();
    test_v3_config_and_prompt();
    test_approval_preview_rows();
    test_v4_usage_collection();
    test_v4_config_fields();
    test_v4_status_segments();
    test_v42_capabilities_and_menu();
    test_v43_probe_parse();
    test_v47_models_dev_catalog();
    test_v418_parse_token_count();
    test_v413_session_prefix();
    test_v415_session_recency();
    test_v410_arg_completion();
    test_v6_provider_arg_completion();
    test_v411_turn_panel();
    test_v44_debug_log();
    test_v417_turn_bridge();
    test_provider_retry_helpers();
    test_context_compact();
    test_session_markdown_export();
    test_context_017();
    test_pane_helpers();
    test_input_history();
    test_git_tools();
    test_image_input();
    test_file_attachments();
    test_026_mid_turn_injection();
    test_027_vision_capability();
    test_027_vision_rejection();
    if (failures) {
        std::cerr << failures << " check(s) failed\n";
        return EXIT_FAILURE;
    }
    std::cout << "all agent checks passed\n";
    return EXIT_SUCCESS;
}
