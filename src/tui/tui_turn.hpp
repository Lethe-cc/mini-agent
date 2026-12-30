#pragma once
// Internal TUI turn/approval cluster (design 019 P4 / §8 TuiState first slice).
// TurnState owns the shared turn/approval control state; run_loop aliases its
// members so existing main-thread code is unchanged. The worker body lives in
// tui_turn.cpp and only reads snapshots + writes bridge/result (join-then-read).
#include <atomic>
#include <cstddef>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include "mini_agent/config.hpp"
#include "mini_agent/file.hpp" // 028: FileAttachment staging + text blocks
#include "mini_agent/loop.hpp"
#include "mini_agent/provider.hpp"
#include "mini_agent/tools.hpp"
#include "mini_agent/tui_bridge.hpp"

namespace mini_agent::tui {

struct TurnResult {
    bool ok = false;
    bool aborted = false;
    std::string reply;
    std::string error;
    TokenUsage usage;
    ActualReasoning reasoning;
    int http_status = 0;
    bool network_error = false;
    // 2026-12-23 fix: run_turn ended with the tool-round budget exhausted and
    // the model still requesting tools (its closing calls were stripped). The
    // reply may be empty -- the UI must say WHY the turn stopped.
    bool budget_exhausted = false;
    // 026: image payloads the loop pruned from the stored history at commit
    // (metadata for the transcript note; success-only, same boundary).
    std::size_t images_pruned = 0;
    // 026 fix: attachments this turn never got to commit (provider error or
    // user abort -- run_turn mutates the stored chat only on success). The
    // UI puts them back into /image staging so an immediate resend repeats
    // the SAME request instead of silently dropping the images.
    std::vector<ImageAttachment> images_returned;
    // 028: same rule for staged text-file attachments (/attach) -- a failed or
    // interrupted turn hands them back so the retry resends the same blocks.
    std::vector<FileAttachment> files_returned;
};

struct TurnState {
    TurnBridge bridge;
    std::atomic<bool> abort_requested{false};
    std::atomic<bool> turn_done{false};
    TurnResult result;
    std::atomic<bool> reasoning_live{false};
    // 027 M2 (design 027 §5.2): session-scoped "this route rejects image
    // parts", set by the provider after a matched 400; later turns keep
    // sending text markers only. Owner = main thread (reset on model or
    // provider switch, same reset point as reasoning readings); worker
    // writes via the ProviderConfig pointer while its turn runs.
    std::atomic<bool> images_unsupported{false};
    std::atomic<bool> approval_abort{false};
    std::set<std::string> session_allowed_tools;
    std::mutex session_allowed_mutex;
    AppConfig config_snapshot;
    std::size_t max_tool_rounds = 0;
    std::unique_ptr<ToolRegistry> tool_registry;
    std::string approval_policy;
};

// Worker body: runs one turn off-thread. Writes S.result / S.turn_done only;
// screen/logger stay on the main thread. `chat` is the stored session chat
// (run_turn commits to it only on success). `images` are the 026 attachments
// the user staged for this turn (moved in; empty for a normal text turn).
// `files` are the 028 text-file attachments staged via /attach (moved in):
// split into pre-built `<file>` blocks on options.file_blocks; any image the
// text channel sniffed out joins `images` before the split.
void run_turn_worker(TurnState& S, const AppConfig& turn_config, Chat& chat, std::string user_msg,
                     std::vector<ImageAttachment> images = {},
                     std::vector<FileAttachment> files = {});

} // namespace mini_agent::tui
