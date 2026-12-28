#include "mini_agent/chat.hpp"

#include <nlohmann/json.hpp>

#include "mini_agent/image.hpp" // 026: base64_decode (payload validation on load)

namespace mini_agent {

std::string_view role_to_string(Role role) noexcept {
    switch (role) {
    case Role::System:
        return "system";
    case Role::User:
        return "user";

    case Role::Assistant:
        return "assistant";
    case Role::Tool:
        return "tool";
    }
    return "user"; // unreachable; silences compiler warnings without UB
}

std::optional<Role> role_from_string(std::string_view name) noexcept {
    if (name == "system")
        return Role::System;
    if (name == "user")
        return Role::User;
    if (name == "assistant")
        return Role::Assistant;
    if (name == "tool")
        return Role::Tool;
    return std::nullopt;
}

bool operator==(const ToolCall& lhs, const ToolCall& rhs) noexcept {
    return lhs.id == rhs.id && lhs.name == rhs.name && lhs.arguments_json == rhs.arguments_json;
}

bool operator==(const ImagePart& lhs, const ImagePart& rhs) noexcept {
    return lhs.media_type == rhs.media_type && lhs.data_b64 == rhs.data_b64;
}

bool operator==(const Message& lhs, const Message& rhs) noexcept {
    return lhs.role == rhs.role && lhs.content == rhs.content &&
           lhs.tool_call_id == rhs.tool_call_id && lhs.tool_calls == rhs.tool_calls &&
           lhs.images == rhs.images;
}

void Chat::add(Message message) {
    messages_.push_back(std::move(message));
}

void Chat::update_system_workspace(const std::string& workspace) {
    if (messages_.empty() || messages_.front().role != Role::System)
        return;
    auto& content = messages_.front().content;
    const std::string marker = "Workspace: ";
    const auto start = content.find(marker);
    if (start == std::string::npos)
        return; // custom prompt without the line: leave it alone
    const auto end = content.find('\n', start);
    if (end == std::string::npos)
        return; // malformed: no line terminator to splice at
    content = content.substr(0, start) + marker + workspace + content.substr(end);
}

bool Chat::append_system_note(std::string_view note) {
    if (messages_.empty() || messages_.front().role != Role::System)
        return false;
    messages_.front().content.append(note);
    return true;
}

std::string chat_to_json(const Chat& chat) {
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& message : chat.messages()) {
        nlohmann::json entry;
        entry["role"] = std::string(role_to_string(message.role));
        entry["content"] = message.content;
        if (message.tool_call_id) {
            entry["tool_call_id"] = *message.tool_call_id;
        }
        if (!message.tool_calls.empty()) {
            entry["tool_calls"] = nlohmann::json::array();
            for (const auto& call : message.tool_calls) {
                entry["tool_calls"].push_back(
                    {{"id", call.id}, {"name", call.name}, {"arguments", call.arguments_json}});
            }
        }
        // 026 (design 026 §4): images ride as a NEUTRAL side field, same
        // rule as tool_calls (008 5.2): storage stays vendor-neutral and
        // `content` stays a string, so the Provider owns the wire mapping
        // and every text-only message serializes byte-identically.
        if (!message.images.empty()) {
            entry["images"] = nlohmann::json::array();
            for (const auto& part : message.images) {
                entry["images"].push_back(
                    {{"media_type", part.media_type}, {"data", part.data_b64}});
            }
        }
        arr.push_back(std::move(entry));
    }
    return arr.dump();
}

std::optional<Chat> chat_from_json(std::string_view text, std::string* error) {
    auto parsed = nlohmann::json::parse(text, nullptr, false);
    if (parsed.is_discarded()) {
        if (error)
            *error = "invalid JSON in message history";
        return std::nullopt;
    }
    if (!parsed.is_array()) {
        if (error)
            *error = "message history must be a JSON array";
        return std::nullopt;
    }
    Chat chat;
    std::size_t index = 0;
    for (const auto& entry : parsed) {
        ++index;
        if (!entry.is_object()) {
            if (error)
                *error = "message #" + std::to_string(index) + " is not an object";
            return std::nullopt;
        }
        auto role_it = entry.find("role");
        if (role_it == entry.end() || !role_it->is_string()) {
            if (error)
                *error = "message #" + std::to_string(index) + " has no role string";
            return std::nullopt;
        }
        auto role = role_from_string(role_it->get<std::string_view>());
        if (!role) {
            // Fail closed on unknown roles (design 007 section 5.5).
            if (error)
                *error = "message #" + std::to_string(index) + " has unknown role";
            return std::nullopt;
        }
        auto content_it = entry.find("content");
        if (content_it == entry.end() || !content_it->is_string()) {
            if (error)
                *error = "message #" + std::to_string(index) + " has no content string";
            return std::nullopt;
        }
        Message message;
        message.role = *role;
        message.content = content_it->get<std::string>();
        if (auto tid_it = entry.find("tool_call_id"); tid_it != entry.end()) {
            if (!tid_it->is_string()) {
                if (error)
                    *error = "message #" + std::to_string(index) + " tool_call_id is not a string";
                return std::nullopt;
            }
            message.tool_call_id = tid_it->get<std::string>();
        }
        // tool_calls: fail-closed on any malformed entry (design 008 section
        // 5.2). An assistant message with an empty array parses as "no tool
        // calls" and the field is dropped, matching the omit-while-empty rule.
        if (auto calls_it = entry.find("tool_calls"); calls_it != entry.end()) {
            if (!calls_it->is_array()) {
                if (error)
                    *error = "message #" + std::to_string(index) + " tool_calls is not an array";
                return std::nullopt;
            }
            std::size_t call_index = 0;
            for (const auto& call_node : *calls_it) {
                ++call_index;
                if (!call_node.is_object()) {
                    if (error)
                        *error = "message #" + std::to_string(index) + " tool_call #" +
                                 std::to_string(call_index) + " is not an object";
                    return std::nullopt;
                }
                auto str_field = [&](const char* key, std::string* out) -> bool {
                    auto it = call_node.find(key);
                    if (it == call_node.end() || !it->is_string()) {
                        if (error)
                            *error = "message #" + std::to_string(index) + " tool_call #" +
                                     std::to_string(call_index) + " missing string '" + key + "'";
                        return false;
                    }
                    *out = it->get<std::string>();
                    return true;
                };
                ToolCall call;
                if (!str_field("id", &call.id) || !str_field("name", &call.name) ||
                    !str_field("arguments", &call.arguments_json)) {
                    return std::nullopt;
                }
                message.tool_calls.push_back(std::move(call));
            }
        }
        // images (026): fail-closed on any malformed entry, same discipline
        // as tool_calls. An empty array parses as "no images" and the field
        // is dropped (omit-while-empty rule).
        if (auto images_it = entry.find("images"); images_it != entry.end()) {
            if (!images_it->is_array()) {
                if (error)
                    *error = "message #" + std::to_string(index) + " images is not an array";
                return std::nullopt;
            }
            // 026 fix: only User messages may carry images. The build path
            // guarantees it (attach_images rides the turn's User message) and
            // the wire mapping would turn a tool/assistant images field into
            // an array content the OpenAI contract forbids for those roles;
            // a hand-edited file must fail here instead of reaching that
            // shape (026 §6 "user-attached only" as an enforced invariant).
            if (!images_it->empty() && *role != Role::User) {
                if (error)
                    *error = "message #" + std::to_string(index) +
                             " carries images but is not a user message";
                return std::nullopt;
            }
            std::size_t image_index = 0;
            for (const auto& image_node : *images_it) {
                ++image_index;
                const std::string where =
                    "message #" + std::to_string(index) + " image #" + std::to_string(image_index);
                if (!image_node.is_object()) {
                    if (error)
                        *error = where + " is not an object";
                    return std::nullopt;
                }
                ImagePart part;
                auto str_field = [&](const char* key, std::string* out) -> bool {
                    auto it = image_node.find(key);
                    if (it == image_node.end() || !it->is_string() ||
                        it->get<std::string>().empty()) {
                        if (error)
                            *error = where + " missing string '" + key + "'";
                        return false;
                    }
                    *out = it->get<std::string>();
                    return true;
                };
                if (!str_field("media_type", &part.media_type) ||
                    !str_field("data", &part.data_b64))
                    return std::nullopt;
                // Payload must be valid base64 (a hand-edited or truncated
                // file fails here instead of reaching the gateway).
                if (!base64_decode(part.data_b64)) {
                    if (error)
                        *error = where + " data is not valid base64";
                    return std::nullopt;
                }
                message.images.push_back(std::move(part));
            }
        }
        chat.add(std::move(message));
    }
    return chat;
}

Chat build_compact_request(const Chat& history, std::string_view previous_summary) {
    // 015 (design 015 §4C): bounded transcript so the summary request
    // itself cannot overflow the window it is meant to relieve.
    constexpr std::size_t kPerMessageChars = 1500;
    constexpr std::size_t kTranscriptChars = 60000;
    auto clip_bytes = [](const std::string& text, std::size_t cap) {
        if (text.size() <= cap)
            return text;
        std::size_t end = cap;
        // Never cut mid-codepoint: back off continuation bytes (10xxxxxx).
        while (end > 0 && (static_cast<unsigned char>(text[end]) & 0xC0) == 0x80)
            --end;
        return text.substr(0, end) + " [...truncated]";
    };
    std::vector<std::string> lines;
    for (const auto& message : history.messages()) {
        if (message.role == Role::System)
            continue; // the leading prompt is carried verbatim, not summarized
        std::string label(role_to_string(message.role));
        if (message.role == Role::Tool && !message.tool_calls.empty())
            label += "(" + message.tool_calls.front().name + ")";
        lines.push_back(label + ": " + clip_bytes(message.content, kPerMessageChars));
    }
    std::string transcript;
    for (const auto& line : lines)
        transcript += line + "\n";
    if (transcript.size() > kTranscriptChars && lines.size() > 2) {
        // Keep head and tail, drop the middle: the newest work and the
        // original goal matter most; the omission is explicit.
        const std::size_t keep = lines.size() / 3;
        std::string head;
        std::string tail;
        for (std::size_t i = 0; i < keep; ++i)
            head += lines[i] + "\n";
        for (std::size_t i = lines.size() - keep; i < lines.size(); ++i)
            tail += lines[i] + "\n";
        transcript = head + "[... middle omitted ...]\n" + tail;
    }
    Chat request;
    if (!history.messages().empty() && history.messages().front().role == Role::System)
        request.add(Message{history.messages().front()});
    Message instruction;
    instruction.role = Role::User;
    // 017 (design 017 §2.2): structured handoff checkpoint with the
    // opencode discipline (no restating setup the next agent receives
    // separately, unanswered questions verbatim, workflow state, exact
    // paths/errors) plus Zed's Pitfalls section. Iterative compaction
    // merges into the previous checkpoint instead of re-summarizing it.
    std::string text =
        "This is a context-compaction request. Summarize the transcript below into a "
        "structured handoff checkpoint for another agent resuming the work. Use EXACTLY "
        "these sections (omit only truly empty ones):\n"
        "## Goal\n## Constraints & Preferences\n## Progress (Done / In Progress / Blocked)\n"
        "## Key Decisions\n## Next Steps\n## Pitfalls (approaches tried that failed -- do not "
        "retry them)\n## Critical Context\n"
        "Rules: do not restate the system prompt or repository conventions (the next agent "
        "receives them separately); carry forward unanswered user questions verbatim; "
        "preserve workflow state (uncommitted/committed/pushed); preserve exact file paths, "
        "symbols, commands and error strings; do not mention the compaction itself. Output "
        "only the summary, no preamble.\n";
    if (!previous_summary.empty()) {
        text += "An existing checkpoint follows in <previous-summary> tags: merge the new "
                "transcript into it. Newer history wins; drop information that is stale or "
                "resolved.\n<previous-summary>\n" +
                std::string(previous_summary) + "\n</previous-summary>\n";
    }
    text += "\n--- transcript ---\n" + transcript;
    instruction.content = std::move(text);
    request.add(std::move(instruction));
    return request;
}

} // namespace mini_agent
