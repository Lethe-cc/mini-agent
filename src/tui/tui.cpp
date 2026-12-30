// Self-drawn minimal TUI (ADR 003) implementing the frame model and
// interaction contract of design 007 section 5.6.
//
// Rendering (5.6 rule 2; supersedes 5.4's "alternate screen" note): inline
// main-screen rendering. Committed history prints once and lives in the
// terminal's native scrollback; only a small "live region" (response tail,
// composer, status) is redrawn in place. No alternate screen, no full diff.
#include "mini_agent/tui.hpp"

#include "mini_agent/context.hpp"
#include "mini_agent/highlight.hpp"
#include "mini_agent/tui_bridge.hpp"

#include "mini_agent/log.hpp"
#include "mini_agent/loop.hpp"
#include "mini_agent/mcp.hpp"
#include "mini_agent/md.hpp"
#include "mini_agent/models_dev.hpp"
#include "mini_agent/provider.hpp"
#include "mini_agent/tools.hpp"

#include <nlohmann/json.hpp>

#include <poll.h>
#include <pwd.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "tui_preview.hpp"
#include "tui_screen.hpp"
#include "tui_sidebar.hpp"
#include "tui_turn.hpp"
#include "tui_slash.hpp"
#include "tui_input.hpp"
#include "tui_frame.hpp"
#include "tui_keys.hpp"
#include "tui_workers.hpp"

namespace mini_agent::tui {

int run_loop(AppConfig& config, Session& session, SessionStore& store, const TuiOptions& options) {
    RawMode raw(STDIN_FILENO);
    std::signal(SIGINT, SIG_IGN); // Ctrl-C must arrive as byte 0x03, not a signal

    LiveScreen screen;
    // 019 §8: TurnState owns the shared turn/approval control state; aliases
    // keep the existing main-thread code byte-identical.
    TurnState S;
    auto& bridge = S.bridge;
    auto& abort_requested = S.abort_requested;
    auto& turn_done = S.turn_done;
    auto& result = S.result;
    auto& reasoning_live = S.reasoning_live;
    auto& images_unsupported = S.images_unsupported; // 027 M2
    auto& approval_abort = S.approval_abort;
    auto& session_allowed_tools = S.session_allowed_tools;
    auto& session_allowed_mutex = S.session_allowed_mutex;
    auto& config_snapshot = S.config_snapshot;
    auto& max_tool_rounds = S.max_tool_rounds;
    auto& tool_registry = S.tool_registry;
    auto& approval_policy = S.approval_policy;
    auto cols_now = [] {
        const int c = term_columns();
        return c > 0 ? static_cast<std::size_t>(c) : 80u;
    };
    bool exiting{false};
    std::thread worker;
    std::string composer;
    std::size_t cursor = 0; // caret byte offset in composer (codepoint boundary)
    std::string last_user;
    std::vector<std::string> pending; // Pi-style Enter queue (5.6 v1.x #1)
    // 026 (design 026 §4): images staged by /image, sent with the NEXT turn
    // and cleared by it (also cleared on a session switch). Payloads live in
    // memory only until run_turn commits them into the history.
    std::vector<mini_agent::ImageAttachment> pending_images;
    // 028 (design 028 §4.4): text files staged by /attach (sniffed non-image),
    // sent with the NEXT turn and cleared by it (also on a session switch).
    // Same lifecycle as pending_images; budgets are separate (kMaxFile*).
    std::vector<mini_agent::FileAttachment> pending_files;
    // 027 M2: the degraded-route hint shows once per route (re-armed when
    // images_unsupported resets on a model/profile switch).
    bool vision_notice_shown = false;
    // Single-line ↑/↓ history (2026-11-01 arrow-key request): hist_pos ==
    // history.size() means the draft slot (what the user is typing now).
    // Seeded from the restored session so --session resumes recall too.
    std::vector<std::string> history;
    for (const auto& m : session.chat.messages())
        if (m.role == Role::User && !m.content.empty() && m.content.front() != '/' &&
            m.content.rfind(mini_agent::kAutoAttachedMarker, 0) != 0)
            history.push_back(m.content);
    // Design 023 (P2): persisted sanitized slash lines join recall after
    // the chat seed (exact interleaving with old chat lines is not
    // recoverable; time-order approximation documented in 023 §4).
    {
        std::vector<std::string> names;
        names.reserve(config.providers.size());
        for (const auto& p : config.providers)
            names.push_back(p.name);
        for (auto& l : load_slash_history(input_history_path(store.root()), names))
            history.push_back(std::move(l));
    }
    std::size_t hist_pos = history.size();
    std::string history_draft;
    auto make_logger = [&config] {
        return std::make_unique<Logger>(
            Logger::resolve_path(config).value_or(std::filesystem::path{}));
    };
    auto logger = make_logger();
    // v4.9: /session switches the live session in-process, so the banner/
    // status id is a mutable copy of the launch id, not TuiOptions itself.
    std::string active_session_id = options.session_id;
    // v4.15: temp mode is mutable too. `/session new` from a temp session
    // keeps it temp; `/session <id>` resumes a saved session and ends it
    // (the target is a normal, persisted session).
    bool temp_mode = options.temp;
    logger->event("session_open", {{"mode", "tui"},
                                   {"id", active_session_id},
                                   {"model", config.current.model},
                                   {"log", logger->enabled() ? "on" : "off"}});
    // v7 (design 013 §5.2): one metadata event when a v1 file was migrated
    // in memory; the file itself is rewritten on the next save.
    if (config.migrated_from_v1)
        logger->event("config_migrate", {{"from", "1"}, {"to", "2"},
                                         {"profiles", std::to_string(config.providers.size())}});
    bool secret_input = false; // /login: mask composer echo
    std::string secret_field;  // target key when secret_input
    // Model discovery (2026-11-02 request): a separate short-lived worker
    // queries GET {base_url}/models so the frame loop never blocks on it.
    // The result is read only after join(), mirroring `result`/`turn_done`.
    std::thread models_worker;
    std::atomic<bool> models_done{false};
    bool models_running = false;
    ModelsResult models_result;
    AuthProbe auth; // ACTIVE profile's verdict, shown by /config too
    // v6: per-profile verdicts survive provider switches ("" = unnamed).
    // `auth` always mirrors the active profile's map entry.
    std::map<std::string, AuthProbe> auth_probes;
    std::string models_fingerprint; // every target's name+url+key, '\n'-joined (not a hash)
    std::chrono::steady_clock::time_point models_start;
    bool model_menu_open = false;
    std::vector<std::string> model_choices; // display labels backing the open menu
    // v6: selection target for each model_choices row (provider "" = keep
    // the active profile). Parallel to model_choices, same lifecycle.
    std::vector<std::pair<std::string, std::string>> model_choice_targets;
    // v4.3 (design 010 §13): one-shot context-window probe worker, same
    // join-then-read discipline as models_worker (screen/logger stay on
    // the main thread).
    std::thread probe_worker;
    std::atomic<bool> probe_done{false};
    bool probe_running = false;
    ProbeResult probe_result;
    // 015 (design 015 §4C): /compact summary worker, same join-then-read
    // discipline as probe_worker. The summary replaces session.chat ONLY
    // on the main thread after a successful join; failure/abort leaves
    // the history untouched.
    std::thread compact_worker;
    std::atomic<bool> compact_done{false};
    bool compact_running = false;
    CompactResult compact_result;
    // v4.2 (design 010 §11): capability metadata from the last successful
    // /models fetch (main-thread only; the worker fills models_result.caps).
    std::vector<ModelCapabilities> model_caps;
    bool reasoning_menu_open = false;
    std::vector<std::string> reasoning_choices; // efforts backing the open menu
    int tab_state = 0;
    // v4.13 (maintainer request): session-id snapshot for /session Tab
    // completion + prefix resolution. Readdir is cheap but not free, so it
    // refreshes on edges only: entering/leaving the /session arg tier, and a
    // completed turn (the save that creates the file). Also part of render()'s
    // input cache, so a refresh legitimately yields a new frame.
    std::vector<std::string> session_ids;
    bool session_ids_stale = true;
    auto refresh_session_ids = [&store, &session_ids, &session_ids_stale] {
        std::string err;
        session_ids = store.list(&err); // empty on error: hints just get shorter
        session_ids_stale = false;
    };
    bool streaming = false;
    std::size_t last_prompt_chars = 0;
    // v4 status-bar state: usage readings folded from successful turns
    // (main-thread only, written after worker join). When no provider ever
    // reported usage, the ctx reading falls back to a character estimate
    // of the outgoing chat, recomputed lazily at turn boundaries.
    long long status_completion_tokens = 0;
    // 017 (design 017 §2.1): provider-billed anchor (baseline = chat size
    // minus the final assistant reply at commit), overflow synthesis and
    // the one-shot pressure hint. All cleared by reset_usage_readings.
    std::optional<UsageAnchor> usage_anchor;
    long long exceeded_tokens = 0;
    bool pressure_hint_consumed = false;
    // v4.2: reasoning ACTUALLY observed in responses (status preference).
    bool status_reasoning_seen = false;
    std::string status_reasoning_actual;
    // v6 (design 012): profile names for /login and /provider completion.
    auto provider_name_list = [&] {
        std::vector<std::string> names;
        names.reserve(config.providers.size());
        for (const auto& p : config.providers)
            names.push_back(p.name);
        return names;
    };
    // v4.2: cached capability lookup for the current model (empty when the
    // gateway exposed no metadata or the model is not in the list).
    auto caps_for_model = [&]() -> ModelCapabilities {
        for (const auto& cap : model_caps)
            if (cap.id == config.current.model)
                return cap;
        return {};
    };
    auto effective_window = [&]() -> long long {
        long long window = config.current.context_window;
        // v4.2.1: config stays authoritative, but an unset window falls
        // back to the gateway's advertised context_length (cached caps).
        if (window <= 0)
            window = caps_for_model().context_length;
        // v4.7 (design 010 §18): pi-style static catalog last.
        if (window <= 0) {
            if (const auto limits = lookup_models_dev(config.current.base_url, config.current.model))
                window = limits->context;
        }
        return window;
    };
    auto context_reading = [&]() -> StatusInputs {
        StatusInputs inputs;
        inputs.context_window = effective_window();
        inputs.reasoning_effort = config.current.reasoning_effort;
        inputs.completion_tokens = status_completion_tokens;
        inputs.reasoning_seen = status_reasoning_seen;
        inputs.reasoning_actual = status_reasoning_actual;
        // 017: THE single reading (anchor+tail / full estimate / exceeded
        // synthesis) -- status, /context and the hint all consume this.
        const auto reading =
            mini_agent::context_reading(session.chat, usage_anchor, exceeded_tokens);
        inputs.context_tokens = reading.used;
        inputs.context_estimated = reading.estimated;
        inputs.context_exceeded = reading.exceeded;
        inputs.breakdown = reading.breakdown;
        return inputs;
    };
    // 017 (design 017 §2.1): one commit line per threshold crossing; the
    // hint never auto-compacts (015 decision). Re-arms below threshold.
    auto maybe_pressure_hint = [&] {
        const auto inputs = context_reading();
        const long long threshold = pressure_threshold(inputs.context_window);
        if (threshold <= 0)
            return;
        if (inputs.context_tokens >= threshold) {
            if (!pressure_hint_consumed) {
                pressure_hint_consumed = true;
                screen.commit("[hint] context at " +
                              std::to_string(inputs.context_tokens * 100 / inputs.context_window) +
                              "% of window · consider /compact (history stays until you run it)");
            }
        } else {
            pressure_hint_consumed = false;
        }
    };
    // v4: switching models invalidates every usage reading (the window and
    // all prior counts belong to the old route).
    auto reset_usage_readings = [&] {
        status_completion_tokens = 0;
        usage_anchor.reset(); // 017: prefix changed, the anchor is void
        exceeded_tokens = 0;
        pressure_hint_consumed = false;
        status_reasoning_seen = false; // v4.2: evidence belongs to the old model
        status_reasoning_actual.clear();
        reasoning_menu_open = false;
        reasoning_choices.clear();
    };
    // v6 (design 012 §5.4): provider switching. `auth` always mirrors the
    // active profile's map entry; per-profile verdicts survive the switch.
    // The capability cache is invalidated (it belongs to the old route) and
    // every usage reading resets, exactly like a cross-route model change.
    auto switch_active_profile = [&] {
        auth = auth_probes[config.current.name]; // default-constructed on first sight
        model_caps.clear();
        reset_usage_readings();
        // 027 M2: the degradation flag belongs to the route too.
        images_unsupported.store(false, std::memory_order_relaxed);
        vision_notice_shown = false;
    };
    auto turn_start = steady_now();
    auto last_ctrl_c = std::chrono::steady_clock::time_point{};

    const auto banner_model = config.current.model.empty() ? std::string("(no model)") : config.current.model;
    // v4.15: tag the id with how it was chosen (temp | resumed | new).
    const char* session_tag = temp_mode ? "temp" : (options.resumed ? "resumed" : "new");
    // 0.8.0: the banner carries the build version (MINI_AGENT_VERSION is
    // defined for agent_core by CMake; fallback keeps foreign builds sane).
#ifndef MINI_AGENT_VERSION
#define MINI_AGENT_VERSION "0.0.0-dev"
#endif
#ifndef MINI_AGENT_COMMIT
#define MINI_AGENT_COMMIT "unknown"
#endif
#ifndef MINI_AGENT_BUILD_TIME
#define MINI_AGENT_BUILD_TIME "unknown"
#endif
    screen.commit("mini-agent v" MINI_AGENT_VERSION " · model=" + banner_model +
                  " · session=" + active_session_id + " (" + session_tag + ")");
    if (!config.complete()) {
        // Names only the next missing step: the three commands save
        // independently, so they may be supplied one per sitting.
        screen.commit("[warn] LLM not configured · " + config_next_hint(config) +
                      " (env vars also work)");
    } else {
        // Fully configured from a previous run: the stored key has not been
        // checked against the provider yet in this process.
        screen.commit(auth_status_line(auth));
    }
    screen.commit("Enter sends; Enter while streaming queues; Ctrl-C/Esc interrupt; "
                  "Ctrl-C twice quits; Ctrl-Z shell; /help; Tab completes");

    // v2 tool layer (design 008 section 5.4): registry, approval bridge.
    std::string tool_note;
    S.tool_registry = build_tool_registry(config, &tool_note);
    // v4.11 turn panel (design 010 §21): live process rows during a turn.
    // `running_tool` is set by on_tool_start (worker thread) and cleared
    // by on_tool -- both through TurnBridge's tool queue; `reasoning_live`
    // is set by the SSE parser the first time a reasoning delta arrives.
    bool show_sysinfo = true; // v4.12: /sysinfo on|off toggle
    // v4.13: right sidebar (workspace tree + changed files). Data comes
    // from a short-lived worker (fs walk + `git status --porcelain`): the
    // frame loop must not block, same join-then-read discipline as the
    // models fetch. Refresh triggers: /sidebar on, turn completion, /cwd,
    // /session switch.
    bool show_sidebar = false;
    std::thread sidebar_worker;
    std::atomic<bool> sidebar_done{false};
    bool sidebar_running = false;
    bool sidebar_stale = false; // refresh requested while a scan ran
    SidebarResult sidebar_result;
    // v4.14: sidebar focus mode (Ctrl-F): arrow keys walk selectable rows,
    // Enter inserts the file path into the composer, Esc leaves. Index is
    // into rows/paths; navigation skips non-selectable entries.
    bool sidebar_focus = false;
    std::size_t sidebar_sel = 0;
    // 018: single-level browser current dir (empty = workspace root). Enter on
    // a directory / "." / ".." navigates; the git "changed:" section is unaffected.
    std::string sidebar_browse;
    // 018 (design 018): preview pane -- a closable, scrollable view rendered
    // in the live region (extra_rows); the transcript only gets open/closed
    // marker lines. Main-thread only, same discipline as screen/logger.
    struct PreviewPaneState {
        bool open = false;
        std::string path;
        std::string body;
        std::vector<std::string> lines;
        std::size_t scroll = 0;
        std::size_t rendered_cols = 0;
    } preview_pane;
    // 018: SGR mouse reporting, enabled only while the pane is open so normal
    // terminal text-selection is unaffected the rest of the time. 1000=button
    // events, 1006=SGR encoding; wheel up/down arrive as button 64/65.
    auto set_preview_mouse = [](bool on) {
        const char* seq = on ? "\x1b[?1000h\x1b[?1006h" : "\x1b[?1000l\x1b[?1006l";
        ::fwrite(seq, 1, std::strlen(seq), stdout);
        ::fflush(stdout);
    };
    auto close_preview_pane = [&] {
        if (!preview_pane.open)
            return;
        preview_pane.open = false;
        set_preview_mouse(false);
        screen.commit(tint(colors_enabled(), "2", "[preview] closed: " + preview_pane.path));
        logger->event("preview_close", {{"path", preview_pane.path}});
    };
    // Completed tool rows for THIS turn, kept for the panel even after
    // drain_tool_events commits them to history (the panel is the turn's
    // process view; history scrolls away).
    std::vector<std::string> panel_tool_rows;
    bool approval_expanded = false;
    // Allowlist names are snapshotted per turn like the rest of config;
    // /tools and slash handlers rebuild both the registry and this copy.
    S.config_snapshot = config;
    S.max_tool_rounds = config.max_tool_rounds;
    bool tools_active = false; // any tool round ran in the current turn
    if (!tool_note.empty())
        screen.commit("[info] " + tool_note + " · lazy start on first call · /tools");
    S.approval_policy = // mutable via /approve while worker idle
        config.tool_approval.empty() ? std::string("ask") : config.tool_approval;
    if (approval_policy == "off" && !tool_registry->empty()) {
        screen.commit("[warn] tool_approval=off: tools run WITHOUT asking");
        logger->event("tools", {{"status", "auto"}, {"approval", "off"}});
    }
    logger->event("tools", {{"status", "ready"},
                            {"approval", approval_policy},
                            {"servers", std::to_string(config.mcp_servers.size())},
                            {"builtin", tool_registry->empty() ? "no" : "yes"}});

    // 026 auto-attach: a file tool refused an image ("images are
    // user-attached only") -- stage THAT image for the next message so the
    // user's next Enter carries it. Consent model: staging is visible
    // ([auto] line), reversible (/image clear), and NOTHING sends without
    // the user submitting a message. Reuses the exact /image rule set:
    // workspace bounds, sniffing, budgets (image_stage_fits). The hint path
    // came from the tool's own resolved path, so it is already inside the
    // workspace; re-validation here is defense in depth, not trust.
    auto auto_attach_image = [&](const std::string& resolved_path) {
        if (!config.image_auto_attach)
            return; // main-thread-only: start_turn consumes staging after the
                    // worker join, so pending_images has a single writer here
        std::string root_text = config.workspace;
        if (root_text.empty()) {
            std::error_code ec;
            root_text = std::filesystem::canonical(std::filesystem::current_path(), ec).string();
            if (ec)
                return;
        }
        std::string image_error;
        auto loaded = mini_agent::load_image_attachments(
            std::filesystem::path(root_text), {resolved_path}, mini_agent::kMaxImagesPerTurn,
            mini_agent::kMaxImageBytes, &image_error);
        if (!loaded || loaded->empty()) {
            screen.commit(tint(colors_enabled(), "2",
                               "[hint] auto-attach skipped: " +
                                   sanitize_display(image_error.empty() ? std::string("unreadable")
                                                                        : image_error)));
            return;
        }
        for (auto& attachment : *loaded) {
            const bool already =
                std::any_of(pending_images.begin(), pending_images.end(),
                            [&](const mini_agent::ImageAttachment& staged) {
                                return staged.display_path == attachment.display_path;
                            });
            if (already) {
                screen.commit(tint(colors_enabled(), "2",
                                   "[hint] " + sanitize_display(attachment.display_path) +
                                       " already staged · /image shows the list"));
                continue;
            }
            std::string fit_error;
            if (!mini_agent::image_stage_fits(pending_images, attachment, &fit_error)) {
                screen.commit(tint(
                    colors_enabled(), "2",
                    "[hint] auto-attach skipped: " +
                        sanitize_display(fit_error.empty() ? std::string("unfit") : fit_error)));
                continue;
            }
            screen.commit("[auto] " +
                          sanitize_display(mini_agent::image_summary_line(attachment.display_path,
                                                                          attachment.media_type,
                                                                          attachment.raw_bytes)) +
                          " staged for your next message · Enter sends · /image clear");
            logger->event("image_auto_attach", {{"bytes", std::to_string(attachment.raw_bytes)}});
            pending_images.push_back(std::move(attachment));
        }
    };
    // 026 fix (D2) + auto-attach coexistence: a failed/interrupted turn hands
    // its sent attachments back, but a mid-turn auto-attach may have staged
    // NEW images into pending_images meanwhile. Merge (dedup by display
    // path, per-turn gates re-applied) instead of replacing -- neither the
    // user's staging nor the auto-staged offer may silently vanish.
    auto restore_staged_images = [&](std::vector<mini_agent::ImageAttachment>& returned) {
        for (auto& attachment : returned) {
            const bool dup = std::any_of(pending_images.begin(), pending_images.end(),
                                         [&](const mini_agent::ImageAttachment& staged) {
                                             return staged.display_path == attachment.display_path;
                                         });
            if (dup)
                continue;
            std::string fit_error;
            if (!mini_agent::image_stage_fits(pending_images, attachment, &fit_error)) {
                screen.commit(tint(colors_enabled(), "2",
                                   "[hint] returned image dropped (turn budget): " +
                                       sanitize_display(attachment.display_path)));
                continue;
            }
            pending_images.push_back(std::move(attachment));
        }
    };
    // 028: same return rule for staged text files. Dedup by display path,
    // re-apply the per-turn text gates -- a mid-turn /attach could have added
    // files while the failed turn ran, so merge rather than replace.
    auto restore_staged_files = [&](std::vector<mini_agent::FileAttachment>& returned) {
        for (auto& attachment : returned) {
            const bool dup = std::any_of(pending_files.begin(), pending_files.end(),
                                         [&](const mini_agent::FileAttachment& staged) {
                                             return staged.display_path == attachment.display_path;
                                         });
            if (dup)
                continue;
            std::string fit_error;
            if (!mini_agent::file_stage_fits(pending_files, attachment, &fit_error)) {
                screen.commit(tint(colors_enabled(), "2",
                                   "[hint] returned file dropped (turn budget): " +
                                       sanitize_display(attachment.display_path)));
                continue;
            }
            pending_files.push_back(std::move(attachment));
        }
    };
    auto drain_tool_events = [&] {
        // 014: provider retries are metadata-only log events (no history
        // row -- the streaming state word already covers the wait).
        for (const auto& retry : bridge.drain_retry_events()) {
            logger->event("provider_retry", {{"attempt", std::to_string(retry.attempt)},
                                             {"status", std::to_string(retry.http_status)},
                                             {"wait_ms", std::to_string(retry.wait_ms)}});
        }
        for (const auto& round : bridge.drain_tool_events()) {
            screen.commit(tool_activity_line(round.tool_name, round.arguments_json, round.executed,
                                             round.is_error, round.elapsed_ms, round.result_bytes));
            // v5 (design 011): echo the applied diff / preview body right
            // after the activity row -- edit -> diff -> effect in one
            // transcript flow.
            for (const auto& row :
                 result_preview_rows(round.tool_name, round.result_preview,
                                     round.preview_is_markdown, round.preview_lang, cols_now()))
                screen.commit(row);
            // v4.11: the panel keeps the whole turn's rows (history scrolls).
            panel_tool_rows.push_back(tool_activity_line(round.tool_name, round.arguments_json,
                                                         round.executed, round.is_error,
                                                         round.elapsed_ms, round.result_bytes));
            tools_active = true;
            // 026 auto-attach: two shapes, never both for one refusal --
            // D8 (summary): the loop injected the image into THIS turn's
            // next request, echo the row so the user sees what happened;
            // D7 (hint): injection off/failed, stage for the next message.
            if (!round.image_auto_summary.empty()) {
                screen.commit("[auto] " + sanitize_display(round.image_auto_summary) +
                              " attached to THIS turn (the model can see it now)");
                logger->event("image_auto_attach", {{"scope", "turn"}});
            } else if (!round.image_hint_path.empty()) {
                auto_attach_image(round.image_hint_path);
            }
        }
    };

    auto approval_pending = [&] {
        return bridge.approval_pending();
    };
    // Answer the pending approval with the UI key semantics (008 5.4):
    // y allow once, n deny, a allow-name for the session, Esc/Ctrl-C deny.
    auto answer_approval = [&](int key) {
        ToolCall call = bridge.approval_call(); // snapshot under the slot mutex
        int answer = 2;
        bool handled = true;
        switch (key) {
        case 'y':
        case 'Y':
            answer = 1;
            break;
        case 'a':
        case 'A':
            answer = 3;
            break;
        case 'n':
        case 'N':
            answer = 2;
            break;
        case '?':
            approval_expanded = !approval_expanded;
            handled = false;
            break;
        default:
            handled = false; // other keys are held (swallowed) while pending
            break;
        }
        if (!handled)
            return;
        // Session-allow is per tool NAME, argument-blind: say so out loud
        // at the moment of consent, loudest for run_bash (any shell command).
        if (answer == 3) {
            if (call.name == "run_bash") {
                screen.commit("[warn] session-allow: EVERY run_bash command now runs "
                              "unapproved (this session)");
            } else {
                screen.commit("[info] session-allow: every " + call.name +
                              " call runs unapproved this session (any arguments)");
            }
        }
        bridge.answer_approval(answer);
        logger->event("tool_approve",
                      {{"tool", call.name},
                       {"decision", answer == 1 ? "allow" : (answer == 3 ? "session" : "deny")}});
    };

    // 026: start_turn consumes `pending_images` itself (staged by /image),
    // so every existing call site -- Enter, both pending-queue drains -- sends
    // attachments without knowing about them.
    auto start_turn = [&](const std::string& text) {
        close_preview_pane(); // 018: streaming needs the live region
        if (worker.joinable())
            worker.join();
        std::vector<mini_agent::ImageAttachment> images;
        images.swap(pending_images); // staging belongs to the send that used it
        std::vector<mini_agent::FileAttachment> files;
        files.swap(pending_files); // 028: text files stage the same way
        config_snapshot = config; // refresh after join, before worker start
        last_user = text;
        // 026: the transcript echo shows what was attached (paths only --
        // the payload never reaches the screen), matching the marker lines
        // run_turn mirrors into the stored message text.
        for (const auto& image : images) {
            if (!last_user.empty())
                last_user.push_back('\n');
            last_user += mini_agent::image_summary_line(image.display_path, image.media_type,
                                                        image.raw_bytes);
        }
        // 028: text files echo a `[file] path · text · size` line too (the
        // inlined block itself is not echoed -- the transcript stays a summary).
        for (const auto& file : files) {
            if (!last_user.empty())
                last_user.push_back('\n');
            last_user += mini_agent::file_summary_line(file);
        }
        bridge.reset_turn();
        abort_requested = false;
        turn_done = false;
        result = TurnResult{};
        reasoning_live = false; // v4.11 panel evidence belongs to the new turn
        panel_tool_rows.clear();
        approval_abort = false;
        approval_expanded = false;
        tools_active = false;
        turn_start = steady_now();
        streaming = true;
        last_prompt_chars = text.size();
        Message user;
        user.role = Role::User;
        user.content = text;
        // Snapshot config for the worker; the provider must be constructed
        // INSIDE the thread (start_turn returns before the worker runs).
        // Intentional snapshot: config mutates on the main thread while the
        // worker runs (/login, /model); the copy is the thread boundary.
        const AppConfig turn_config = config; // NOLINT(performance-unnecessary-copy-initialization)
        // 014: retry events log through the CURRENT logger. The worker
        // parks them in the bridge (data, not a logger pointer): /log may
        // reassign `logger` mid-turn, and only the main thread touches it.
        worker = std::thread([&, turn_config, user_msg = std::move(user),
                              turn_images = std::move(images),
                              turn_files = std::move(files)]() mutable {
            run_turn_worker(S, turn_config, session.chat, user_msg.content, std::move(turn_images),
                            std::move(turn_files));
        });
    };

    auto save_and_report = [&](bool show_progress = false) {
        std::string err;
        if (save_config_file(config, &err)) {
            screen.commit("[ok] config saved (api_key stored in config file, 0600)");
            // Batched entry: after each independently-saved piece, name only
            // what is still missing so the user knows this step landed and
            // what to supply next (possibly in a later session).
            if (show_progress)
                screen.commit(config_next_hint(config));
        } else {
            screen.commit("[warn] config save failed: " + err);
        }
    };

    // Query GET {base_url}/models off-thread (frame loop must not block).
    // v6 (design 012 §5.3): ONE aggregate job per fetch. Every complete
    // profile (url+key set) gets its own sequential GET -- partial profiles
    // are skipped until /login completes them -- plus the unnamed top-level
    // values when they are set and not already covered by a profile (the
    // env-override case). Per-profile failure never blocks the others.
    // Logs only metadata (status/count/elapsed): api_keys never reach the
    // log line, the menu, or any ProviderError text.
    auto start_sidebar = [&] {
        if (!show_sidebar)
            return;
        if (sidebar_running) {
            // A scan is in flight (git status on a big repo can take
            // seconds): NEVER join on the main thread -- that would stall
            // the frame loop (v4.14 regression: cascading smoke failures
            // from a blocked poll tick). Mark stale; the completion
            // handler re-fires once the in-flight scan lands.
            sidebar_stale = true;
            return;
        }
        if (sidebar_worker.joinable())
            sidebar_worker.join(); // previous scan is done: cheap join
        sidebar_result = SidebarResult{};
        sidebar_done = false;
        sidebar_running = true;
        const std::string root =
            config.workspace.empty() ? std::filesystem::current_path().string() : config.workspace;
        const std::string browse = sidebar_browse.empty() ? root : sidebar_browse;
        sidebar_worker = std::thread([&, root, browse] {
            sidebar_result = scan_sidebar(root, browse);
            sidebar_done = true;
        });
    };

    // 018: browser navigation -- enter a directory (or "."/"..") and rescan,
    // keeping sidebar focus so the user can keep walking. Files are handled by
    // the caller (insert / preview), not here.
    auto enter_sidebar_dir = [&](const std::string& dir) {
        std::error_code ec;
        const auto canon = std::filesystem::weakly_canonical(dir, ec);
        if (ec || !std::filesystem::is_directory(canon, ec))
            return;
        sidebar_browse = canon.string();
        sidebar_sel = 0;
        start_sidebar();
        screen.commit("[sidebar] cd " + sanitize_display(sidebar_browse));
    };

    auto start_models_fetch = [&](bool force) {
        if (models_running)
            return;
        // Fetch targets: profile name -> (base_url, api_key). With no
        // profiles (env-only state) fetch the current values once, unnamed
        // (design 013 §5.4); env overrides on top of profiles are annotated
        // in the menu, not fetched as a separate route.
        std::vector<std::pair<std::string, std::pair<std::string, std::string>>> targets;
        std::string fingerprint;
        for (const auto& profile : config.providers) {
            fingerprint += profile.name + '\n' + profile.base_url + '\n' + profile.api_key + '\n';
            if (!profile.base_url.empty() && !profile.api_key.empty())
                targets.emplace_back(profile.name,
                                     std::make_pair(profile.base_url, profile.api_key));
        }
        // v7 (design 013 §5.4): with no profiles (env-only state) fetch the
        // current values once. Under env override the effective route may
        // differ from every stored profile, so fetch it too -- named after
        // current.name so the auth verdict lands on the effective profile.
        if (!config.current.base_url.empty() && !config.current.api_key.empty() &&
            (config.providers.empty() || config.env_override_active)) {
            fingerprint += '\n' + config.current.base_url + '\n' + config.current.api_key + '\n';
            bool covered = false;
            for (auto& [name, creds] : targets) {
                if (name == config.current.name) {
                    // Same profile, env values win over its stored ones.
                    creds = std::make_pair(config.current.base_url, config.current.api_key);
                    covered = true;
                }
            }
            if (!covered)
                targets.emplace_back(config.current.name,
                                     std::make_pair(config.current.base_url, config.current.api_key));
        }
        if (targets.empty())
            return;
        if (!force && fingerprint == models_fingerprint)
            return;
        if (models_worker.joinable())
            models_worker.join();
        models_running = true;
        models_done = false;
        models_result = ModelsResult{};
        model_menu_open = false;
        models_fingerprint = fingerprint;
        models_start = steady_now();
        logger->event("models_list",
                      {{"status", "start"},
                       {"base_url", Logger::redact_url(config.current.base_url)},
                       {"providers", std::to_string(targets.size())}});
        const AppConfig snapshot = config; // thread boundary (like start_turn)
        // The worker computes only the result and sets the flag: `logger` and
        // `screen` are main-thread state (/log reassigns logger), so the
        // completion events and the menu render happen on the main thread.
        models_worker = std::thread([&, snapshot, targets] {
            models_result = fetch_models(snapshot, targets);
            models_done = true;
        });
    };

    // Called after /provider or /login mutates config: auto-discover once
    // at least one target has both halves known (the user's stated request).
    auto maybe_autofetch_models = [&] {
        bool any_ready = !config.current.base_url.empty() && !config.current.api_key.empty();
        for (const auto& profile : config.providers)
            if (!profile.base_url.empty() && !profile.api_key.empty())
                any_ready = true;
        if (any_ready) {
            screen.commit("[info] listing models from provider...");
            start_models_fetch(false);
        }
    };

    // v5 (design 011): show a workspace file to the human without
    // involving the model. Markdown renders; everything else shows verbatim.
    // Read-only, bounded to the session workspace -- the same rule the file
    // tools enforce (ADR 007). Shared by /preview and the sidebar `p` key.
    // 018 (design 018): loader extracted from 011's preview_workspace_file;
    // validation semantics (workspace bounds, regular file, binary reject)
    // unchanged. The body is kept so the pane can re-render on resize.
    auto open_preview_pane = [&](const std::string& path_raw,
                                 const std::string& root_override = "") -> bool {
        // 018 gate: the live region belongs to streaming/compact/approval.
        if (streaming || compact_running || approval_pending()) {
            screen.commit("[info] preview needs an idle turn · wait or Ctrl-C");
            return false;
        }
        std::string body, err;
        if (!load_preview_body(config.workspace, path_raw, &body, &err, root_override)) {
            screen.commit("[error] " + err);
            return false;
        }
        close_preview_pane(); // replacing an open pane leaves a closed marker
        preview_pane.open = true;
        preview_pane.path = path_raw;
        preview_pane.body = std::move(body);
        preview_pane.lines =
            render_preview_lines(colors_enabled(), preview_pane.body, path_raw, cols_now());
        preview_pane.scroll = 0;
        preview_pane.rendered_cols = cols_now();
        sidebar_focus = false; // 018: the pane takes over from sidebar focus
        set_preview_mouse(true);
        screen.commit("[preview] " + sanitize_display(path_raw) + " · " +
                      std::to_string(preview_pane.lines.size()) + " lines · Esc closes");
        logger->event("preview_open",
                      {{"path", path_raw}, {"lines", std::to_string(preview_pane.lines.size())}});
        return true;
    };
    // 025 (design 025): shell escape. Hands the terminal to a child shell so
    // the user can run a command or open $EDITOR without leaving the session
    // or losing the conversation. TRIGGERED ONLY BY A HUMAN KEYSTROKE and
    // deliberately NOT a ToolRuntime: it never reaches the model, the tool
    // registry or --tools (025 section 6 trust boundary).
    auto enter_shell = [&](const std::string& command) {
        // Same idle gate as the preview pane: the live region and the turn
        // worker must be quiescent while another program owns the terminal,
        // and a masked /login prompt must not be interrupted mid-key.
        if (streaming || compact_running || approval_pending() || secret_input) {
            screen.commit("[info] shell needs an idle turn · wait or Ctrl-C");
            return;
        }
        close_preview_pane(); // also disables SGR mouse reporting for the child
        sidebar_focus = false;
        const char* shell_env = ::getenv("SHELL");
        const std::string shell = (shell_env && *shell_env) ? shell_env : "/bin/sh";
        const bool interactive = command.empty();
        // Bare form = interactive shell (the user types their own commands);
        // argument form = one-shot, vim's `:!cmd` equivalent.
        const std::vector<std::string> argv =
            interactive ? std::vector<std::string>{shell, "-i"}
                        : std::vector<std::string>{shell, "-c", command};
        logger->event("shell_escape",
                      {{"status", "start"}, {"mode", interactive ? "interactive" : "command"}});
        screen.clear_live();
        raw.suspend();
        const std::optional<int> code = run_foreground_shell(argv);
        // False = the kernel refused the raw re-apply; the tty then stays in
        // the child's (cooked) mode and key bytes arrive line-buffered. The
        // frame renderer still works, so we keep running but must say so.
        const bool reclaimed = raw.resume();
        // 025 (2026-12-13 maintainer fix): do NOT clear the screen when the
        // terminal answers a cursor position report -- the escape's whole
        // point for `/shell <cmd>` is to SEE the output. Anchor the rebuilt
        // block at the cursor row the child left; anything above stays
        // visible, and frame accounting restarts from a KNOWN row (not a
        // guess). Only a terminal that never answers ESC[6n (or a lost tty)
        // falls back to clear + row 0.
        const std::optional<std::size_t> cpr_row =
            reclaimed ? query_cursor_row(static_cast<std::size_t>(term_rows())) : std::nullopt;
        if (!cpr_row) {
            const char* reset = "\x1b[H\x1b[2J";
            ::fwrite(reset, 1, std::strlen(reset), stdout);
            ::fflush(stdout);
        }
        screen.reset_for_external_output(cpr_row.value_or(0));
        if (!reclaimed) {
            screen.commit("[warn] [shell] terminal modes not reclaimed "
                          "(tty held by another job) · try Ctrl-L, or restart mini-agent");
            logger->event("shell_escape",
                          {{"status", "tty_lost"},
                           {"mode", interactive ? "interactive" : "command"}});
        }
        std::string row;
        if (!code) {
            row = "[warn] [shell] terminal was not ours to hand over "
                  "(mini-agent backgrounded?) · nothing ran";
            logger->event("shell_escape",
                          {{"status", "unavailable"},
                           {"mode", interactive ? "interactive" : "command"}});
        } else {
            const std::string suffix =
                interactive ? " · back in the conversation" : " · output stays above";
            row = "[shell] exit " + std::to_string(*code) + suffix + " · Ctrl-L redraws";
            logger->event("shell_escape", {{"status", *code == 0 ? "ok" : "failed"},
                                           {"mode", interactive ? "interactive" : "command"},
                                           {"exit", std::to_string(*code)}});
        }
        screen.commit(row);
    };
    // v7 (design 013 §5.4): any persisting command auto-creates the default
    // profile when none exists, keeping first-run friction at zero. The
    // caller edits the profile and then refreshes current.
    auto ensure_default_profile = [&] {
        if (!config.providers.empty())
            return;
        ProviderProfile profile;
        profile.name = "default";
        config.providers.push_back(std::move(profile));
        config.active_provider = "default";
    };
    // Persisting edits target the active profile (auto-default first); the
    // caller refreshes current afterwards.
    auto active_profile_for_edit = [&] {
        ensure_default_profile();
        return config.find_provider(config.active_provider);
    };
    // v6 (design 012 §5.2): one selection path for /model and the numbered
    // menu. Cross-profile picks activate the profile first (atomic
    // url+key+model switch). v7: the model id is written into the active
    // profile and current is re-derived; env overrides keep winning on
    // every derivation until the vars are unset and the process restarts.
    auto select_model = [&](const std::string& provider, const std::string& id,
                            const char* source) {
        const bool switch_profile = !provider.empty() && provider != config.active_provider;
        if (switch_profile) {
            if (!config.activate_provider(provider)) {
                screen.commit("[error] unknown provider '" + provider + "'");
                return;
            }
            switch_active_profile();
            logger->event("provider_activate", {{"provider", provider}, {"source", source}});
        }
        ensure_default_profile();
        if (auto* active = config.find_provider(config.active_provider))
            active->model = id;
        config.refresh_current();
        session.meta.model = config.current.model;
        session.meta.provider =
            config.current.name.empty()
                ? std::optional<std::string>()
                : std::optional<std::string>(config.current.name);
        reset_usage_readings(); // v4: window/counts belong to the old model
        // 027 M2: capability belongs to the ROUTE, not the session -- a new
        // model/profile gets a fresh probe. Stored history keeps its image
        // payloads, so the next turn re-presents them to the new route.
        images_unsupported.store(false, std::memory_order_relaxed);
        vision_notice_shown = false;
        if (source == std::string_view("menu"))
            save_and_report(); // menu keeps the legacy quiet save
        else
            save_and_report(true);
        logger->event("model_select",
                      {{"model", config.current.model},
                       {"source", source},
                       {"provider",
                        config.current.name.empty() ? "(none)" : config.current.name}});
        screen.commit("model=" + (config.current.name.empty()
                                      ? config.current.model
                                      : config.current.name + "/" + config.current.model));
        if (config.env_override_active)
            screen.commit("[warn] MINI_AGENT_* env overrides are active: the profile is "
                          "saved, but this process keeps the env endpoint/model until "
                          "the vars are unset and mini-agent restarts");
    };
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wchanges-meaning"
#endif
    struct SlashCtx {
        decltype(screen)& screen;
        decltype(config)& config;
        decltype(session)& session;
        decltype(store)& store;
        decltype(options)& options;
        decltype(cols_now)& cols_now;
        decltype(composer)& composer;
        decltype(cursor)& cursor;
        decltype(last_user)& last_user;
        decltype(pending_images)& pending_images;
        decltype(pending_files)& pending_files;
        decltype(pending)& pending;
        decltype(history)& history;
        decltype(hist_pos)& hist_pos;
        decltype(history_draft)& history_draft;
        decltype(make_logger)& make_logger;
        decltype(logger)& logger;
        decltype(active_session_id)& active_session_id;
        decltype(temp_mode)& temp_mode;
        decltype(secret_input)& secret_input;
        decltype(secret_field)& secret_field;
        decltype(models_running)& models_running;
        decltype(models_done)& models_done;
        decltype(models_result)& models_result;
        decltype(models_worker)& models_worker;
        decltype(model_menu_open)& model_menu_open;
        decltype(model_choices)& model_choices;
        decltype(model_choice_targets)& model_choice_targets;
        decltype(models_fingerprint)& models_fingerprint;
        decltype(models_start)& models_start;
        decltype(model_caps)& model_caps;
        decltype(reasoning_menu_open)& reasoning_menu_open;
        decltype(reasoning_choices)& reasoning_choices;
        decltype(tab_state)& tab_state;
        decltype(probe_running)& probe_running;
        decltype(probe_done)& probe_done;
        decltype(probe_result)& probe_result;
        decltype(probe_worker)& probe_worker;
        decltype(compact_running)& compact_running;
        decltype(compact_done)& compact_done;
        decltype(compact_result)& compact_result;
        decltype(compact_worker)& compact_worker;
        decltype(auth)& auth;
        decltype(auth_probes)& auth_probes;
        decltype(session_ids)& session_ids;
        decltype(session_ids_stale)& session_ids_stale;
        decltype(refresh_session_ids)& refresh_session_ids;
        decltype(streaming)& streaming;
        decltype(last_prompt_chars)& last_prompt_chars;
        decltype(pressure_hint_consumed)& pressure_hint_consumed;
        decltype(status_reasoning_seen)& status_reasoning_seen;
        decltype(provider_name_list)& provider_name_list;
        decltype(caps_for_model)& caps_for_model;
        decltype(effective_window)& effective_window;
        decltype(context_reading)& context_reading;
        decltype(maybe_pressure_hint)& maybe_pressure_hint;
        decltype(reset_usage_readings)& reset_usage_readings;
        decltype(switch_active_profile)& switch_active_profile;
        decltype(turn_start)& turn_start;
        decltype(last_ctrl_c)& last_ctrl_c;
        decltype(show_sysinfo)& show_sysinfo;
        decltype(show_sidebar)& show_sidebar;
        decltype(sidebar_running)& sidebar_running;
        decltype(sidebar_stale)& sidebar_stale;
        decltype(sidebar_focus)& sidebar_focus;
        decltype(sidebar_sel)& sidebar_sel;
        decltype(sidebar_result)& sidebar_result;
        decltype(sidebar_done)& sidebar_done;
        decltype(sidebar_browse)& sidebar_browse;
        decltype(sidebar_worker)& sidebar_worker;
        decltype(preview_pane)& preview_pane;
        decltype(set_preview_mouse)& set_preview_mouse;
        decltype(close_preview_pane)& close_preview_pane;
        decltype(approval_expanded)& approval_expanded;
        decltype(tools_active)& tools_active;
        decltype(panel_tool_rows)& panel_tool_rows;
        decltype(drain_tool_events)& drain_tool_events;
        decltype(approval_pending)& approval_pending;
        decltype(answer_approval)& answer_approval;
        decltype(start_turn)& start_turn;
        decltype(save_and_report)& save_and_report;
        decltype(start_sidebar)& start_sidebar;
        decltype(enter_sidebar_dir)& enter_sidebar_dir;
        decltype(start_models_fetch)& start_models_fetch;
        decltype(maybe_autofetch_models)& maybe_autofetch_models;
        decltype(open_preview_pane)& open_preview_pane;
        decltype(enter_shell)& enter_shell;
        decltype(ensure_default_profile)& ensure_default_profile;
        decltype(active_profile_for_edit)& active_profile_for_edit;
        decltype(select_model)& select_model;
        decltype(bridge)& bridge;
        decltype(abort_requested)& abort_requested;
        decltype(turn_done)& turn_done;
        decltype(result)& result;
        decltype(reasoning_live)& reasoning_live;
        decltype(images_unsupported)& images_unsupported; // 027 M2
        decltype(approval_abort)& approval_abort;
        decltype(session_allowed_tools)& session_allowed_tools;
        decltype(session_allowed_mutex)& session_allowed_mutex;
        decltype(config_snapshot)& config_snapshot;
        decltype(max_tool_rounds)& max_tool_rounds;
        decltype(tool_registry)& tool_registry;
        decltype(approval_policy)& approval_policy;
        decltype(worker)& worker;
        decltype(exiting)& exiting;
    } slash_ctx{screen,
                config,
                session,
                store,
                options,
                cols_now,
                composer,
                cursor,
                last_user,
                pending_images,
                pending_files,
                pending,
                history,
                hist_pos,
                history_draft,
                make_logger,
                logger,
                active_session_id,
                temp_mode,
                secret_input,
                secret_field,
                models_running,
                models_done,
                models_result,
                models_worker,
                model_menu_open,
                model_choices,
                model_choice_targets,
                models_fingerprint,
                models_start,
                model_caps,
                reasoning_menu_open,
                reasoning_choices,
                tab_state,
                probe_running,
                probe_done,
                probe_result,
                probe_worker,
                compact_running,
                compact_done,
                compact_result,
                compact_worker,
                auth,
                auth_probes,
                session_ids,
                session_ids_stale,
                refresh_session_ids,
                streaming,
                last_prompt_chars,
                pressure_hint_consumed,
                status_reasoning_seen,
                provider_name_list,
                caps_for_model,
                effective_window,
                context_reading,
                maybe_pressure_hint,
                reset_usage_readings,
                switch_active_profile,
                turn_start,
                last_ctrl_c,
                show_sysinfo,
                show_sidebar,
                sidebar_running,
                sidebar_stale,
                sidebar_focus,
                sidebar_sel,
                sidebar_result,
                sidebar_done,
                sidebar_browse,
                sidebar_worker,
                preview_pane,
                set_preview_mouse,
                close_preview_pane,
                approval_expanded,
                tools_active,
                panel_tool_rows,
                drain_tool_events,
                approval_pending,
                answer_approval,
                start_turn,
                save_and_report,
                start_sidebar,
                enter_sidebar_dir,
                start_models_fetch,
                maybe_autofetch_models,
                open_preview_pane,
                enter_shell,
                ensure_default_profile,
                active_profile_for_edit,
                select_model,
                bridge,
                abort_requested,
                turn_done,
                result,
                reasoning_live,
                images_unsupported,
                approval_abort,
                session_allowed_tools,
                session_allowed_mutex,
                config_snapshot,
                max_tool_rounds,
                tool_registry,
                approval_policy,
                worker,
                exiting};
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic pop
#endif
    auto handle_slash = [&](std::string_view line) -> bool {
        return handle_slash_impl(slash_ctx, line);
    };

    for (;;) {
        struct pollfd pfd{STDIN_FILENO, POLLIN, 0};
        const int ready = ::poll(&pfd, 1, static_cast<int>(options.frame_ms));
        if (ready > 0 && (pfd.revents & POLLIN)) {
            char buf[256];
            const ssize_t n = ::read(STDIN_FILENO, buf, sizeof(buf));
            if (n <= 0) {
                break; // EOF: Ctrl-D or closed stdin
            }
            if (dispatch_input_impl(slash_ctx, buf, n) == LoopCtl::Exit) {
                goto done;
            }
        }

        // frame: drain buffer snapshot and render live region (5.6 rule 1)

        // Model-list completion: rendered here on the main thread so the
        // worker never touches screen/logger (both are main-thread state).
        if (models_done.load()) {
            models_done = false;
            models_running = false;
            if (models_worker.joinable())
                models_worker.join();
            const auto ms =
                std::chrono::duration_cast<std::chrono::milliseconds>(steady_now() - models_start)
                    .count();
            // v6 (design 012 §5.3): fold every target's sub-result. The
            // credential probe verdict lands in the per-profile map; menu
            // rows aggregate all successful listings (qualified labels when
            // more than one target answered, bare ids for the legacy single
            // route so the existing `models (N)` contract stays intact).
            const bool aggregate = models_result.parts.size() > 1;
            model_choices.clear();
            model_choice_targets.clear();
            model_caps.clear(); // rebuilt from the ACTIVE target below
            std::vector<std::string> failures;
            bool any_ok = false;
            bool active_probed = false;
            for (auto& part : models_result.parts) {
                std::vector<std::pair<std::string, std::string>> list_fields = {
                    {"provider", part.name.empty() ? "(none)" : part.name},
                    {"elapsed_ms", std::to_string(ms)},
                };
                if (part.ok) {
                    any_ok = true;
                    list_fields.emplace_back("status", "ok");
                    list_fields.emplace_back("count", std::to_string(part.ids.size()));
                    logger->event("models_list", list_fields);
                    for (const auto& id : part.ids) {
                        model_choices.push_back(aggregate && !part.name.empty()
                                                    ? part.name + "/" + id
                                                    : id);
                        model_choice_targets.emplace_back(part.name, id);
                    }
                    if (part.name == config.current.name)
                        model_caps = std::move(part.caps); // v4.2
                    part.caps.clear();
                } else {
                    list_fields.emplace_back("status", "error");
                    list_fields.emplace_back("count", "0");
                    list_fields.emplace_back("error", part.error);
                    logger->event("models_list", list_fields);
                    failures.push_back((part.name.empty() ? std::string("(none)") : part.name) +
                                       ": " + part.error);
                }
                // The request is also the credential probe: a 401 means
                // re-enter /login, a 200 with an unparseable body still
                // proves the key is good. Per-profile verdict (design 012).
                AuthProbe probe;
                probe.attempted = true;
                probe.fetch_ok = part.ok;
                probe.http_status = part.http_status;
                probe.network_error = part.network_error;
                probe.model_count = part.ids.size();
                auth_probes[part.name] = probe;
                if (part.name == config.current.name) {
                    auth = probe;
                    active_probed = true;
                }
                std::vector<std::pair<std::string, std::string>> login_fields = {
                    {"status", std::string(auth_log_token(probe))},
                    {"models", std::to_string(probe.model_count)},
                    {"provider", part.name.empty() ? "(none)" : part.name},
                };
                // Only report a status code when one actually arrived: a
                // success path never raised one, and writing `http_status=0`
                // there would read like a bogus response rather than "not
                // applicable".
                if (probe.http_status != 0)
                    login_fields.emplace_back("http_status", std::to_string(probe.http_status));
                logger->event("login", login_fields);
            }
            close_preview_pane(); // 018: menu takes over the live region
            model_menu_open = !model_choices.empty();
            if (model_menu_open) {
                // `<- current` tags the active combination's label.
                const std::string current_label =
                    aggregate && !config.current.name.empty()
                        ? config.current.name + "/" + config.current.model
                        : config.current.model;
                for (const auto& row : model_menu_rows(model_choices, current_label))
                    screen.commit(row);
            } else if (!any_ok) {
                screen.commit("[error] model list failed: " + models_result.error);
            } else {
                screen.commit("[info] provider listed no models; use /model <name>");
            }
            // Failures never block the successful listings: summarize them
            // at the menu tail, one row per failed profile.
            for (const auto& failure : failures)
                screen.commit("[warn] model list failed for " + failure);
            if (active_probed)
                screen.commit(auth_status_line(auth));
        }

        // 015: compact completion (main-thread apply, same join-then-read
        // discipline as the probe).
        if (compact_done.load()) {
            compact_done = false;
            compact_running = false;
            if (compact_worker.joinable())
                compact_worker.join();
            const std::size_t before = session.chat.messages().size();
            if (compact_result.aborted) {
                logger->event("compact",
                              {{"status", "aborted"}, {"before", std::to_string(before)}});
                screen.commit("[interrupted] compact (history unchanged)");
            } else if (!compact_result.error.empty()) {
                logger->event("compact", {{"status", "error"},
                                          {"before", std::to_string(before)},
                                          {"error", compact_result.error}});
                screen.commit("[error] compact failed: " + compact_result.error +
                              " (history unchanged)");
            } else {
                // Replace the transcript with the leading System prompt (if
                // any) + ONE marked User summary. User role, not Assistant:
                // never fabricate model speech; no tool data, no schema bump.
                std::vector<Message> next;
                if (!session.chat.messages().empty() &&
                    session.chat.messages().front().role == Role::System)
                    next.push_back(session.chat.messages().front());
                Message summary;
                summary.role = Role::User;
                summary.content = "[conversation summary]\n" + compact_result.summary;
                next.push_back(std::move(summary));
                // 017: the retained tail follows the summary verbatim.
                next.insert(next.end(), compact_result.tail.begin(), compact_result.tail.end());
                session.chat.replace(std::move(next));
                std::string err;
                if (!temp_mode && !store.save(session, &err)) {
                    screen.commit("[warn] save failed: " + err);
                    logger->event("session_save", {{"status", "error"}, {"error", err}});
                }
                reset_usage_readings(); // the old counts belong to the old history
                logger->event("compact",
                              {{"status", "ok"},
                               {"before", std::to_string(before)},
                               {"after", std::to_string(session.chat.messages().size())},
                               {"pruned", std::to_string(compact_result.pruned)},
                               {"retained", std::to_string(compact_result.tail.size())},
                               {"nudged", compact_result.nudged ? "1" : "0"},
                               {"summary_chars", std::to_string(compact_result.summary.size())}});
                screen.commit("[ok] compacted " + std::to_string(before) +
                              " messages into a "
                              "summary + " +
                              std::to_string(compact_result.tail.size()) + " retained · " +
                              std::to_string(compact_result.pruned) + " tool outputs pruned" +
                              (compact_result.nudged ? " · nudged" : ""));
                maybe_pressure_hint();
            }
            // Drain the steering queue exactly like a turn commit.
            if (!exiting && !pending.empty()) {
                std::string next = std::move(pending.front());
                pending.erase(pending.begin());
                if (next == "/exit") {
                    goto done;
                }
                if (!handle_slash(next)) {
                    if (config.complete()) {
                        start_turn(next);
                    } else {
                        screen.commit("[error] LLM not configured, dropped queued message ·" +
                                      config_next_hint(config));
                    }
                } else {
                    continue; // slash handled, keep rendering idle frame
                }
            }
        }
        // v4.3: window-probe completion (main-thread rendering).
        if (probe_done.load()) {
            probe_done = false;
            probe_running = false;
            if (probe_worker.joinable())
                probe_worker.join();
            if (!probe_result.error.empty()) {
                logger->event("ctx_probe", {{"status", "error"}, {"error", probe_result.error}});
                screen.commit("[error] probe failed: " + probe_result.error);
            } else if (probe_result.outcome.kind == ProbeLimitKind::Window ||
                       probe_result.outcome.kind == ProbeLimitKind::InputCap) {
                // v4.3.1: only a total window or an input cap may become
                // the ctx denominator (the prompt side of the reading).
                const auto kind = probe_result.outcome.kind;
                const long long window = probe_result.outcome.value;
                // v7: the reading belongs to the probed (effective) profile;
                // env-only state keeps it session-only (no profile to save).
                if (auto* probed = config.find_provider(config.current.name)) {
                    probed->context_window = window;
                    config.refresh_current();
                    save_and_report();
                } else {
                    config.current.context_window = window;
                }
                logger->event("ctx_probe",
                              {{"status", "ok"},
                               {"window", std::to_string(window)},
                               {"kind", kind == ProbeLimitKind::Window ? "window" : "input_cap"}});
                screen.commit("[ok] probed " +
                              std::string(kind == ProbeLimitKind::Window ? "context window: "
                                                                         : "input limit: ") +
                              format_token_count(window) + " (" + std::to_string(window) +
                              " tokens) · saved to config (override: /context <tokens>)");
            } else if (probe_result.outcome.kind == ProbeLimitKind::OutputCap) {
                // The gateway's max_tokens validator fired first: that is
                // the OUTPUT cap, not the window. Show it, save nothing.
                logger->event("ctx_probe", {{"status", "output_cap"},
                                            {"value", std::to_string(probe_result.outcome.value)}});
                screen.commit("[info] gateway reported its OUTPUT cap: " +
                              format_token_count(probe_result.outcome.value) + " (" +
                              std::to_string(probe_result.outcome.value) +
                              " tokens) · not the context window · set the window: "
                              "/context <tokens>");
            } else {
                logger->event("ctx_probe", {{"status", "unknown"}});
                screen.commit("[info] gateway accepted the oversized request without reporting a "
                              "limit (silent clamp) · set the window manually: /context <tokens>");
            }
        }

        // v4.13: sidebar scan completion (main-thread rendering).
        if (sidebar_done.load()) {
            sidebar_done = false;
            sidebar_running = false;
            if (sidebar_worker.joinable())
                sidebar_worker.join();
            if (sidebar_stale) {
                sidebar_stale = false;
                start_sidebar(); // the turn/cwd changed mid-scan: rescan
            }
        }

        if (turn_done.load()) {
            streaming = false;
            if (worker.joinable())
                worker.join();
            drain_tool_events(); // last tool rows commit before the reply
            const auto login_before = auth_log_token(auth);
            const auto elapsed_ms =
                std::chrono::duration_cast<std::chrono::milliseconds>(steady_now() - turn_start)
                    .count();
            if (result.ok) {
                // v4: fold this turn's usage into the status-bar readings.
                // prompt side = live context (last round), completion side
                // = session sum. Turns without a usage chunk leave the
                // estimate fallback in play (context_estimated flips).
                if (!result.usage.empty()) {
                    if (result.usage.prompt_tokens > 0 && !session.chat.messages().empty()) {
                        // 017: the billed last request contained everything
                        // except the final assistant reply (run_turn commits
                        // it after the last round) -> anchor baseline.
                        usage_anchor = UsageAnchor{session.chat.messages().size() - 1,
                                                   result.usage.prompt_tokens};
                    }
                    status_completion_tokens += result.usage.completion_tokens;
                }
                exceeded_tokens = 0; // a successful turn clears the synthesis
                // v4.2.1: the reading reflects the LAST successful turn
                // only (no sticky "on"): fold the fresh evidence wholesale,
                // clearing it when this turn showed none.
                status_reasoning_seen = result.reasoning.seen;
                status_reasoning_actual = result.reasoning.effort;
                logger->event("turn", {{"status", "ok"},
                                       {"elapsed_ms", std::to_string(elapsed_ms)},
                                       {"chars_in", std::to_string(last_prompt_chars)},
                                       {"chars_out", std::to_string(result.reply.size())},
                                       {"budget", result.budget_exhausted ? "exhausted" : "ok"},
                                       {"images_dropped", std::to_string(result.images_pruned)}});
                screen.clear_live();
                screen.commit("You: " + last_user);
                // 2026-12-23 fix: a budget-stopped turn often has an EMPTY
                // reply (the stubborn closer streamed no text) -- committing
                // `AI: ` alone is the exact blank line the maintainer
                // reported. Skip the row; the hint below carries the story.
                if (!result.reply.empty() || !result.budget_exhausted) {
                    if (::isatty(STDOUT_FILENO)) {
                        for (auto& para : split_ansi_paragraphs(
                                 md::render(result.reply, cols_now() > 1 ? cols_now() - 1 : 1))) {
                            screen.commit(para);
                        }
                    } else {
                        screen.commit("AI: " + result.reply);
                    }
                }
                // 2026-12-23 fix (maintainer report: a long working turn ended
                // on a bare "AI:"): the model kept requesting tools after the
                // round budget ran out and its closing calls were stripped.
                // Never leave that silent -- name the cause and the way back.
                if (result.budget_exhausted) {
                    screen.commit(tint(colors_enabled(), "2",
                                       "[hint] tool round limit reached (" +
                                           std::to_string(config.max_tool_rounds) +
                                           " rounds) · send another message to keep going · " +
                                           "raise max_tool_rounds in config.json"));
                }
                // 027 M2: one-time notice when this session discovered the
                // route rejects image parts (the provider already retried
                // the stripped request; the reply above came through). Read
                // post-join on the main thread; re-arms on model/profile
                // switch where the flag resets.
                if (images_unsupported.load(std::memory_order_relaxed) && !vision_notice_shown) {
                    vision_notice_shown = true;
                    screen.commit(tint(colors_enabled(), "2",
                                       "[hint] this model rejected image content · later "
                                       "messages send the text markers only · stored "
                                       "history keeps the images (switch models with "
                                       "/model to retry them)"));
                    logger->event("vision_degraded", {{"scope", "session"}});
                }
                // 026: the model saw every image this turn; say so when an
                // older payload left the stored history (never silently).
                if (result.images_pruned) {
                    screen.commit(tint(colors_enabled(), "2",
                                       "[hint] " + std::to_string(result.images_pruned) +
                                           " earlier image(s) dropped from history"
                                           " (image_keep_turns=" +
                                           std::to_string(config.image_keep_turns) + ")"));
                }
                std::string err;
                if (temp_mode) {
                    // v4.15: temp sessions never touch the store.
                } else if (!store.save(session, &err)) {
                    screen.commit("[warn] save failed: " + err);
                    logger->event("session_save", {{"status", "error"}, {"error", err}});
                }
                start_sidebar(); // v4.13: the turn may have changed files
                maybe_pressure_hint(); // 017: one hint line per crossing
            } else if (result.aborted) {
                logger->event("turn",
                              {{"status", "aborted"}, {"elapsed_ms", std::to_string(elapsed_ms)}});
                screen.clear_live();
                screen.commit("[interrupted] You: " + last_user);
                // 026 fix: an interrupted turn never committed, so its staged
                // attachments return to /image staging (the message body was
                // not stored either; resending repeats the same request).
                if (!result.images_returned.empty()) {
                    restore_staged_images(result.images_returned);
                    screen.commit(tint(colors_enabled(), "2",
                                       "[hint] " + std::to_string(pending_images.size()) +
                                           " staged image(s) kept for your next message"));
                }
                // 028 fix: same rule for /attach text files.
                if (!result.files_returned.empty()) {
                    restore_staged_files(result.files_returned);
                    screen.commit(tint(colors_enabled(), "2",
                                       "[hint] " + std::to_string(pending_files.size()) +
                                           " staged file(s) kept for your next message"));
                }
            } else {
                logger->event("turn", {{"status", "error"},
                                       {"elapsed_ms", std::to_string(elapsed_ms)},
                                       {"error", result.error}});
                screen.clear_live();
                screen.commit("You: " + last_user);
                screen.commit("[error] " + result.error);
                // 026 fix: same rule as the abort branch -- the failed turn
                // stored nothing, so the images the user staged are not lost;
                // without this the ↑-recalled retry silently sent text only.
                if (!result.images_returned.empty()) {
                    restore_staged_images(result.images_returned);
                    screen.commit(tint(colors_enabled(), "2",
                                       "[hint] " + std::to_string(pending_images.size()) +
                                           " staged image(s) kept for your next message"));
                }
                // 028 fix: same rule for /attach text files.
                if (!result.files_returned.empty()) {
                    restore_staged_files(result.files_returned);
                    screen.commit(tint(colors_enabled(), "2",
                                       "[hint] " + std::to_string(pending_files.size()) +
                                           " staged file(s) kept for your next message"));
                }
                // v4: a 400 right after we started sending reasoning_effort
                // is most likely the gateway rejecting the field -- name the
                // probable cause and the fix instead of leaving the raw error.
                if (result.http_status == 400 && !config.current.reasoning_effort.empty())
                    screen.commit("[hint] if this gateway does not support reasoning_effort, "
                                  "clear it with /reasoning off (config value is otherwise "
                                  "kept verbatim)");
                // 015 (design 015 §4B) + 017: overflow-shaped 400 (and not
                // a throttling rejection in overflow wording) -> actionable
                // guidance + synthesized Exceeded reading (Zed discipline).
                if (result.http_status == 400 && !overflow_excluded(result.error) &&
                    context_overflow_message(result.error)) {
                    const long long synthesized = std::max(
                        parse_overflow_tokens(result.error).value_or(0), effective_window());
                    if (synthesized > 0)
                        exceeded_tokens = synthesized;
                    screen.commit("[hint] context window exceeded · /compact summarizes "
                                  "history (recent turns kept verbatim, original backed "
                                  "up), or /session new starts fresh");
                }
                if (tools_active)
                    screen.commit("[note] tools already ran this turn; their side "
                                  "effects were not rolled back");
            }
            // The completion request was itself a credential probe, so fold its
            // outcome into the same verdict the model listing feeds: a working
            // chat must read as connected even on providers that expose no
            // /models endpoint (2026-11-02 report: chat replied, the prompt
            // stayed yellow). Only real evidence counts -- an aborted turn or a
            // local protocol error says nothing about the key and leaves the
            // previous verdict alone.
            if (result.ok) {
                auth.attempted = true;
                auth.fetch_ok = true;
                auth.http_status = 0;
                auth.network_error = false;
            } else if (!result.aborted && (result.http_status != 0 || result.network_error)) {
                auth.attempted = true;
                auth.fetch_ok = false;
                auth.http_status = result.http_status;
                auth.network_error = result.network_error;
            }
            // v7: the verdict belongs to the effective profile (the route
            // the turn actually ran on); the map keeps it across switches.
            auth_probes[config.current.name] = auth;
            // The prompt marker is the user-facing feedback (2026-11-02: the
            // [auth] history row that used to go with this is deliberate noise
            // on every first reply), so a chat-driven verdict change is only
            // recorded in the diagnostics log.
            if (auth_log_token(auth) != login_before) {
                std::vector<std::pair<std::string, std::string>> login_fields = {
                    {"status", std::string(auth_log_token(auth))},
                    {"models", std::to_string(auth.model_count)},
                    {"source", "chat"},
                    {"provider",
                     config.current.name.empty() ? "(none)" : config.current.name},
                };
                // Status code only when one actually arrived (same rule as the
                // model-list event: `http_status=0` reads like a bogus reply).
                if (auth.http_status != 0)
                    login_fields.emplace_back("http_status", std::to_string(auth.http_status));
                logger->event("login", login_fields);
            }
            turn_done = false;
            // Drain the steering queue once the turn commits (Pi-style,
            // 5.6 v1.x #1). Skipped while exiting.
            if (!exiting && !pending.empty()) {
                std::string next = std::move(pending.front());
                pending.erase(pending.begin());
                if (next == "/exit") {
                    goto done;
                }
                if (!handle_slash(next)) {
                    if (config.complete()) {
                        start_turn(next);
                    } else {
                        screen.commit("[error] LLM not configured, dropped queued message ·" +
                                      config_next_hint(config));
                    }
                } else {
                    continue; // slash handled, keep rendering idle frame
                }
            }
        } else {
            render_frame_impl(slash_ctx);
        }
    }

done:
    exiting = true;
    abort_requested = true;
    set_preview_mouse(false); // 018: restore normal mouse/selection on exit
    if (worker.joinable())
        worker.join();
    if (models_worker.joinable())
        models_worker.join(); // bounded by its own 15 s curl timeout
    if (probe_worker.joinable())
        probe_worker.join(); // v4.3: bounded by its own 30 s curl timeout
    if (compact_worker.joinable())
        compact_worker.join(); // 015: abort flag set above; bounded by curl timeout
    if (sidebar_worker.joinable())
        sidebar_worker.join(); // v4.13: git scan capped at 5 s
    logger->event("session_close",
                  {{"mode", "tui"}, {"id", session.meta.id}, {"temp", temp_mode ? "1" : "0"}});
    Logger::shutdown_all();
    screen.clear_live();
    if (temp_mode) {
        screen.commit("temp session " + session.meta.id + " discarded (nothing was saved)");
    } else {
        screen.commit("saved session " + session.meta.id + " (resume: mini-agent run --session " +
                      session.meta.id + ")");
    }
    return EXIT_SUCCESS;
}

} // namespace mini_agent::tui
