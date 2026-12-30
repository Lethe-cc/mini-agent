#include "mini_agent/loop.hpp"

#include "mini_agent/file.hpp"  // 028: append_file_blocks (TurnOptions::file_blocks)
#include "mini_agent/image.hpp" // 026: attach_images / prune_images

#include <chrono>
#include <cstddef>
#include <optional>
#include <set>
#include <string>
#include <string_view>

namespace mini_agent {
namespace {

// One provider round-trip inside the turn: returns the completion and
// stages the assistant message (text + any tool_calls) into `staging`.
// 2026-12-23 fix: the closing (no-tools) round passes strip_tools=true -- if
// the model STILL answered with tool_calls they can never execute, so the
// staged message keeps only its text (orphan tool_calls would poison history
// replay; see run_turn's budget_exhausted).
CompletionResult ask_provider(Chat& staging, Provider& provider, const std::string& tools_json,
                              const std::function<void(std::string_view)>& on_delta,
                              const ShouldAbort& should_abort, bool strip_tools = false) {
    auto result = provider.complete_chat(staging, tools_json, on_delta, should_abort);
    Message assistant;
    assistant.role = Role::Assistant;
    assistant.content = result.text;
    if (!strip_tools)
        assistant.tool_calls = result.tool_calls; // copy: caller still reads them
    staging.add(std::move(assistant));
    return result;
}

ToolResult execute_one(ToolRegistry& registry, const ToolCall& call,
                       const ShouldAbort& should_abort) {
    const auto started = std::chrono::steady_clock::now();
    auto finish = [&](ToolResult result) {
        result.elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - started)
                                .count();
        return result;
    };
    auto* runtime = registry.find(call.name);
    if (!runtime) {
        // Unknown tool: fold into an error result so the model can
        // self-correct instead of crashing the loop (008 5.2).
        return finish(ToolResult{"no such tool: " + call.name + " (check /tools listing)", true});
    }
    try {
        auto result = runtime->call(call, should_abort);
        result.text = cap_tool_output(result.text, BuiltinRuntime::kOutputLimitBytes);
        return finish(std::move(result));
    } catch (const ProviderError&) {
        throw; // transport-level errors keep their kind
    } catch (const std::exception& e) {
        return finish(ToolResult{std::string("tool runtime error: ") + e.what(), true});
    }
}

} // namespace

std::string run_turn(Chat& chat, Provider& provider, std::string_view user_input,
                     const std::function<void(std::string_view)>& on_delta,
                     const ShouldAbort& should_abort, const TurnOptions& options) {
    Message user;
    user.role = Role::User;
    user.content.assign(user_input);
    // 026 (design 026 §4): attachments ride the same message the model
    // sees; attach_images mirrors a marker line into the text body so the
    // transcript, /context and /compact stay meaningful without knowing
    // anything about images.
    if (!options.images.empty())
        attach_images(&user, options.images);
    // 028 (design 028 §5): text-file blocks append AFTER the image markers,
    // inline into the same body. Content stays a plain string -- the request,
    // storage and export paths are untouched (zero wire/schema change).
    if (!options.file_blocks.empty())
        append_file_blocks(&user, options.file_blocks);

    // Outgoing history = stored history + this user message. The stored
    // chat is only mutated once the whole turn (all tool rounds included)
    // succeeded, so a failed turn leaves history at the previous turn
    // boundary (design 007 section 5 + 008 section 4). A context
    // compressor would choose what `outgoing` holds here without ever
    // touching `chat` (007 5.5).
    Chat staging;
    for (const auto& message : chat.messages()) {
        staging.add(Message{message});
    }
    staging.add(Message{user});

    const bool tools_enabled = options.tools != nullptr && !options.tools->empty();
    const std::string tools_json = tools_enabled ? options.tools->to_openai_tools_json() : "";
    const ShouldAbort abort = options.should_abort ? options.should_abort : should_abort;

    std::set<std::string> session_allowed; // Approval::AllowSession scope
    std::string final_text;
    // 2026-12-23 fix: the closing round ran WITHOUT tools advertised, yet the
    // model answered with tool_calls (live: qwen3.8-flash, content empty, a
    // pending run_bash) -- the turn ended silently "AI:" blank and the stored
    // assistant carried orphan tool_calls (no Tool result will ever follow;
    // strict gateways reject such a history on replay). Track it, strip the
    // unrunnable calls at staging, and report through budget_exhausted_out.
    bool budget_exhausted = false;
    // Set when the max-rounds note had to travel as a tail User message
    // (no leading System prompt to fold it into); commit skips this staging
    // index so the note never reaches the stored history.
    std::optional<std::size_t> limit_note;
    // v4: per-turn usage roll-up (see TurnOptions::usage_out semantics).
    TokenUsage turn_usage;
    bool usage_seen = false;
    ActualReasoning turn_reasoning; // v4.2

    // kUnlimitedToolRounds: the guard keeps the induction honest (round++
    // would UB-overflow at SIZE_MAX), last_round effectively never fires --
    // tools stay advertised until the model stops on its own.
    for (std::size_t round = 0;
         options.max_tool_rounds == kUnlimitedToolRounds || round <= options.max_tool_rounds;
         ++round) {
        const bool last_round = round == options.max_tool_rounds;
        std::string tools_for_round = (tools_enabled && !last_round) ? tools_json : std::string();
        if (tools_enabled && last_round) {
            // Budget exhausted: ask for a final summary WITHOUT tools. The
            // note is staging-only and never persisted (008 5.2 max-rounds
            // rule).
            //
            // It also must not sit at the tail as a System message: strict
            // OpenAI-compatible gateways answer HTTP 400 "System message
            // must be at the beginning." for any System message that is not
            // messages[0] (live with vLLM behind LiteLLM, 2026-11-19), and
            // the rejected round discards the whole turn. So fold it into
            // the leading prompt; with no leading prompt (system_prompt
            // disabled, pre-v3 session) fall back to a tail User message,
            // which every template accepts.
            static constexpr std::string_view kLimitNote =
                "Tool round limit reached for this turn. Reply with your best summary now; "
                "do not request more tools.";
            const std::string folded = "\n\n" + std::string(kLimitNote);
            if (!staging.append_system_note(folded)) {
                Message note;
                note.role = Role::User;
                note.content = kLimitNote;
                staging.add(std::move(note));
                limit_note = staging.messages().size() - 1;
            }
        }
        // The closing round strips unrunnable tool_calls from the STAGED
        // message (see ask_provider); non-final rounds stage verbatim.
        auto result = ask_provider(staging, provider, tools_for_round, on_delta, abort,
                                   tools_enabled && last_round);
        // v4: last round's prompt_tokens wins (live context reading);
        // completion/total accumulate across rounds (workload reading).
        if (!result.usage.empty()) {
            usage_seen = true;
            turn_usage.prompt_tokens = result.usage.prompt_tokens;
            turn_usage.completion_tokens += result.usage.completion_tokens;
            turn_usage.total_tokens += result.usage.total_tokens;
            turn_usage.reasoning_tokens += result.usage.reasoning_tokens;
        }
        // v4.2: OR the evidence flags, keep the last echoed effort.
        if (result.reasoning.seen) {
            turn_reasoning.seen = true;
            turn_reasoning.has_reasoning_tokens =
                turn_reasoning.has_reasoning_tokens || result.reasoning.has_reasoning_tokens;
            if (!result.reasoning.effort.empty())
                turn_reasoning.effort = result.reasoning.effort;
        }
        // Without a registry nothing can execute: keep exact v1 semantics
        // and treat any tool_calls the model hallucinated as ignorable.
        if (!tools_enabled || !result.has_tool_calls() || last_round) {
            if (last_round && tools_enabled && result.has_tool_calls()) {
                // Closing round: the model still wanted tools but the budget is
                // gone and they were never advertised. ask_provider already kept
                // them out of staging (orphan protection); flag it so the UI can
                // say the turn stopped for a reason (2026-12-23 maintainer
                // report: a blank "AI:" after a long working turn).
                budget_exhausted = true;
            }
            final_text = std::move(result.text);
            break;
        }
        // v2.0 executes calls sequentially (008 section 2 non-goal).
        // 026 D8: images auto-attached from tool refusals this round, in
        // call order; appended as ONE synthetic User message AFTER all of
        // this round's Tool messages (strict gateways require
        // assistant(tool_calls) -> tool* -> user, never an interleaved
        // user).
        std::vector<ImageAttachment> injected;
        for (const auto& call : result.tool_calls) {
            bool executed = false;
            ToolResult tool_result;
            const bool pre_allowed = session_allowed.count(call.name) != 0;
            if (options.approve && !pre_allowed) {
                const Approval decision = options.approve(call);
                if (decision == Approval::AllowSession) {
                    session_allowed.insert(call.name);
                }
                if (decision == Approval::Deny) {
                    tool_result = ToolResult{"user denied this tool invocation", true};
                } else {
                    executed = true;
                    if (options.on_tool_start)
                        options.on_tool_start(call); // v4.11 panel: running
                    tool_result = execute_one(*options.tools, call, abort);
                }
            } else {
                executed = true;
                if (options.on_tool_start)
                    options.on_tool_start(call); // v4.11 panel: running
                tool_result = execute_one(*options.tools, call, abort);
            }
            if (abort()) {
                throw ProviderError(ProviderErrorKind::Cancelled, "request cancelled");
            }
            // 026 D8 (design 026 §4.5): a file tool refused an image because
            // only user-attached images reach the model's vision input. When
            // auto-attach is on, DELIVER it in this same turn: the model's
            // next round sees the attachment and self-corrects, no user
            // round trip. The refusal text stays as-is (the tool result is
            // the honest record); consent is the tool call the user already
            // approved -- injection only completes that call's delivery
            // through the one channel that works. Budget: the SAME per-turn
            // gates as user staging, so injection can never push the request
            // past what load_image_attachments would have allowed.
            if (options.auto_attach_tool_images && !tool_result.image_path_hint.empty()) {
                std::string attach_error;
                auto loaded = load_image_attachment_resolved(
                    std::filesystem::path(tool_result.image_path_hint), kMaxImageBytes,
                    &attach_error);
                std::vector<ImageAttachment> staged_now = options.images;
                staged_now.insert(staged_now.end(), injected.begin(), injected.end());
                if (loaded && image_stage_fits(staged_now, *loaded, &attach_error)) {
                    tool_result.image_auto_summary = image_summary_line(
                        loaded->display_path, loaded->media_type, loaded->raw_bytes);
                    injected.push_back(std::move(*loaded));
                    // Consumed: the UI must not also stage it for the next
                    // message (double delivery). A FAILED injection keeps the
                    // hint -- the TUI falls back to the D7 staging path (next
                    // message, visible [auto] row), so the image is delayed
                    // by one turn, never lost.
                    tool_result.image_path_hint.clear();
                }
            }
            if (options.on_tool) {
                options.on_tool(call, tool_result, executed);
            }
            Message tool_message;
            tool_message.role = Role::Tool;
            tool_message.content = std::move(tool_result.text);
            tool_message.tool_call_id = call.id;
            staging.add(std::move(tool_message));
        }
        if (!injected.empty()) {
            Message auto_attached;
            auto_attached.role = Role::User;
            auto_attached.content.assign(kAutoAttachedMarker);
            attach_images(&auto_attached, std::move(injected));
            staging.add(std::move(auto_attached));
        }
    }

    // Commit: the whole turn lands in the stored chat at once (008 5.2).
    if (options.budget_exhausted_out)
        *options.budget_exhausted_out = budget_exhausted; // 2026-12-23 fix
    if (options.usage_out && usage_seen) {
        *options.usage_out = turn_usage; // same commit boundary as history
    }
    if (options.reasoning_out && turn_reasoning.seen) {
        *options.reasoning_out = turn_reasoning; // v4.2, same boundary
    }
    // staging layout: [original prefix][user][assistant/tool ...]. The
    // transient max-rounds note either rode inside the leading System
    // message of the copy above (never committed, since the loop starts at
    // prefix + 1) or sits at `limit_note` as a tail User message.
    const std::size_t prefix = chat.messages().size();
    chat.add(std::move(user));
    for (std::size_t i = prefix + 1; i < staging.messages().size(); ++i) {
        if (limit_note && i == *limit_note)
            continue; // transient limit note
        const auto& message = staging.messages()[i];
        if (message.role == Role::System)
            continue; // defensive: no System message belongs after the prefix
        chat.add(Message{message});
    }
    // 026 (design 026 §5): image payloads are pruned at the commit boundary,
    // once -- the live history is then the only rule set (requests, the
    // session file and the context reading all inherit the bound) instead of
    // a second request-side filter. The model DID see every image this turn
    // (staging carried it), and the text marker survives, so the transcript
    // stays honest about what was said.
    {
        bool any_images = false;
        for (const auto& message : chat.messages()) {
            if (!message.images.empty()) {
                any_images = true;
                break;
            }
        }
        if (any_images) {
            auto pruned = prune_images(chat.messages(), options.image_keep_turns);
            if (pruned.dropped)
                chat.replace(std::move(pruned.messages));
            if (options.images_pruned_out)
                *options.images_pruned_out = pruned.dropped;
        } else if (options.images_pruned_out) {
            *options.images_pruned_out = 0;
        }
    }
    return final_text;
}

} // namespace mini_agent
