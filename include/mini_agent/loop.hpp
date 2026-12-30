#pragma once

#include <cstddef>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "mini_agent/chat.hpp"
#include "mini_agent/image.hpp" // 026: TurnOptions::images (ImageAttachment), prune_images
#include "mini_agent/provider.hpp"
#include "mini_agent/tools.hpp"

namespace mini_agent {

// max_tool_rounds sentinel (config.json spells it -1; AppConfig carries it):
// the loop never reaches its closing round, tools stay advertised until the
// model stops on its own. The context window becomes the only limit --
// /compact is the user's lever then, the loop sets none.
constexpr std::size_t kUnlimitedToolRounds = ~static_cast<std::size_t>(0);

// v2 loop options (design 008 section 5.2). All-default TurnOptions ==
// exact v1 single-shot behavior (regression hook, section 7).
struct TurnOptions {
    // nullptr or empty registry -> no tools are advertised at all.
    ToolRegistry* tools = nullptr;
    // kUnlimitedToolRounds (config.json -1) == no budget, no closing round.
    std::size_t max_tool_rounds = 128;
    // Asked once per invocation before execution. Empty approver + non-
    // empty registry == auto-allow (CLI `ask --tools auto` and tests);
    // the interactive default is an approver that prompts (ADR 006).
    ToolApprover approve;
    // UI hook: fires after each tool call is decided. `executed` false =
    // denied by the approver (result carries the refusal note).
    std::function<void(const ToolCall&, const ToolResult&, bool executed)> on_tool;
    // v4.11 (design 010 §21): fires once per call AFTER approval and
    // BEFORE execution -- lets the TUI panel show a running tool. Not
    // fired for denied calls (they go straight to on_tool).
    std::function<void(const ToolCall&)> on_tool_start;
    // Abort hook applied to tool execution as well (kills bash group,
    // stops MCP calls between rounds). Null treated as never-abort.
    ShouldAbort should_abort;
    // v4 (design 010): optional out-pointer accumulating provider usage
    // across the turn's round trips. Semantics chosen for the status bar:
    // prompt_tokens = the LAST round's prompt size (the live context
    // reading), completion_tokens/total_tokens = sums over all rounds
    // (workload/cost reading). Only written when the whole turn succeeded
    // (same commit boundary as the chat history); zero when no provider
    // in the chain reported usage.
    TokenUsage* usage_out = nullptr;
    // v4.2 (design 010 §11): optional out-pointer for reasoning evidence
    // OBSERVED in the responses (effort echo / reasoning tokens / content
    // deltas). Written on success only; `seen` ORs across rounds, the
    // echoed effort keeps the last non-empty value.
    ActualReasoning* reasoning_out = nullptr;
    // 2026-12-23 (max-rounds fix): optional out-flag, set true when the turn
    // ended because the tool-round budget ran out AND the model still wanted
    // tools in the closing round (its closing tool_calls are stripped: they
    // can never execute, and storing them would leave orphan calls that
    // strict gateways reject on replay). Success-only, same commit boundary.
    bool* budget_exhausted_out = nullptr;
    // 026 (design 026 §4): images attached to THIS turn's user message,
    // already loaded + validated (media_type sniffed, base64 encoded). The
    // loop appends them to the User message and mirrors a marker line into
    // its text body, so the transcript / /context / /compact keep working.
    std::vector<ImageAttachment> images;
    // 028 (design 028 §5): text-file attachments for THIS turn's user message,
    // pre-formatted into `<file path="...">...</file>` blocks (the loop already
    // ran build_file_block via the loaders). Appended to the User message body
    // AFTER the image marker lines, so content stays a plain string -- zero wire,
    // schema or Provider change (the whole point of 028). Callers split a loaded
    // FileAttachment set: images -> options.images (026 path, prune applies),
    // text blocks -> options.file_blocks (this, orthogonal to prune_images).
    std::vector<std::string> file_blocks;
    // 026: how many recent User turns keep image payloads once the turn is
    // committed (default 3, matching AppConfig; the current turn's rounds all
    // see the image because it rides the same staging copy). Older payloads
    // are pruned at the commit boundary, so the live history -- and therefore
    // every later request and the session file -- stays bounded without a
    // second request-side rule set. 0 = keep none (payloads never persist
    // past the turn that sent them).
    std::size_t image_keep_turns = 3;
    // 026 D8 (design 026 §4.5): mid-turn auto-attach. When a file tool
    // refuses an image (image_path_hint set), the loop loads it and appends
    // a synthetic "[auto-attached]" User message to the SAME turn's next
    // request -- the model sees the picture without any user round trip.
    // Consent: the user already approved this tool call; injection only
    // routes its result through the one channel that reaches vision input.
    // Off (default) keeps the pre-D8 behavior: the hint falls through to
    // the UI, which may stage it for the NEXT message.
    bool auto_attach_tool_images = false;
    // 026: optional out-count of image payloads pruned at commit (metadata
    // for the UI note; untouched when the turn failed). The stored-history
    // byte budget itself is kMaxImageSessionBytes (image.hpp): sizing it is
    // a storage-protocol decision tied to SessionStore::kMaxFileBytes, not a
    // per-turn option, so it is deliberately not configurable here.
    std::size_t* images_pruned_out = nullptr;
};

// Runs one user turn, possibly several provider round-trips when the model
// requests tools. Appends the user message, every intermediate assistant
// tool-call message and Tool result, and the final assistant reply to
// `chat` ONLY when the whole turn succeeded: a ProviderError (or abort)
// anywhere leaves the stored history at the previous turn boundary, even
// though executed tools keep their system side effects (design 007 section
// 5 + 008 section 4/6). Returns the final assistant text.
std::string run_turn(
    Chat& chat, Provider& provider, std::string_view user_input,
    const std::function<void(std::string_view)>& on_delta,
    const ShouldAbort& should_abort = [] { return false; }, const TurnOptions& options = {});

} // namespace mini_agent
