#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace mini_agent {

// Full v1+v2 role set (design 007 section 5.5): Tool exists now so session
// files written by future tool rounds still parse with older builds.
enum class Role { System, User, Assistant, Tool };

std::string_view role_to_string(Role role) noexcept;
std::optional<Role> role_from_string(std::string_view name) noexcept;

// One model-requested tool invocation (v2, design 008 section 5.2). The
// storage shape is vendor-neutral ({id, name, arguments}); the Provider
// maps to and from the OpenAI wire shape. `arguments_json` is the raw
// JSON text produced by the model -- never parsed here (fail-closed
// philosophy: the tool server/runtime is the final arbiter).
struct ToolCall {
    std::string id;
    std::string name;
    std::string arguments_json;

    friend bool operator==(const ToolCall& lhs, const ToolCall& rhs) noexcept;
};

// 026 (image input): one image carried by a message. The storage shape is
// vendor-neutral -- {media_type, base64 payload} split out of the data URI;
// the Provider maps it to the OpenAI `image_url` wire shape, session files
// store it as a neutral block (same rule as ToolCall, design 008 5.2).
// Deliberately no `kind` tag yet: images are the only non-text attachment
// this build sends, so a discriminant would be dead weight; the text body
// stays in Message::content (single source -- the transcript, token
// estimates, /compact and the export keep working unchanged).
struct ImagePart {
    std::string media_type; // sniffed from magic bytes: "image/png" ...
    std::string data_b64;   // base64 of the raw bytes, no data-URI prefix

    friend bool operator==(const ImagePart& lhs, const ImagePart& rhs) noexcept;
};

struct Message {
    Role role = Role::User;
    std::string content;
    // "Omit while empty" rule (design 007 section 5.5, filled in v2):
    // tool_call_id is set on Tool-role replies; tool_calls only on
    // Assistant messages that request invocations.
    std::optional<std::string> tool_call_id;
    std::vector<ToolCall> tool_calls;
    // 026: empty for every text-only message, so serialization and the
    // request body stay byte-identical to pre-026 (regression hook).
    std::vector<ImagePart> images;

    // The four-argument form every existing call site (src + tests) uses.
    // Declared because 026 appended a fifth member: without it, aggregate
    // initialization would trip -Werror=missing-field-initializers at every
    // site. Images are set explicitly (see attach_images), never here.
    Message() = default;
    Message(Role message_role, std::string message_content,
            std::optional<std::string> message_tool_call_id = std::nullopt,
            std::vector<ToolCall> message_tool_calls = {})
        : role(message_role), content(std::move(message_content)),
          tool_call_id(std::move(message_tool_call_id)), tool_calls(std::move(message_tool_calls)) {
    }

    // True when either tool field is non-empty: forces session files to
    // schema_version 2 so v1 builds refuse rather than silently drop them
    // (design 008 section 4: orphan Tool messages would replay wrongly).
    bool has_tool_data() const noexcept {
        return tool_call_id.has_value() || !tool_calls.empty();
    }
    // 026: forces schema_version 3. A pre-026 build reading the array
    // content either fails closed or (once tolerant) silently drops the
    // image, so an old binary must refuse instead.
    bool has_image_data() const noexcept {
        return !images.empty();
    }

    friend bool operator==(const Message& lhs, const Message& rhs) noexcept;
};

class Chat {
  public:
    void add(Message message);
    const std::vector<Message>& messages() const noexcept {
        return messages_;
    }
    // 015 (design 015 §5): wholesale history replacement, used by /compact
    // to swap the transcript for one summary message. No validation here:
    // the caller owns the shape (same contract as add()).
    void replace(std::vector<Message> messages) {
        messages_ = std::move(messages);
    }
    // v3 (design 009 section 5.5): rewrites the `Workspace:` line inside
    // the FIRST System message (the default prompt) when the session's
    // workspace changes via /cwd. No-op when no leading System message or
    // no such line exists. Everything else in the prompt is untouched.
    void update_system_workspace(const std::string& workspace);

    // Appends `note` to the leading System message in place. Returns false
    // (and changes nothing) when there is no leading System message.
    //
    // Exists because strict OpenAI-compatible gateways (vLLM behind
    // LiteLLM) answer HTTP 400 "System message must be at the beginning."
    // for any System message that is not messages[0], so a transient
    // in-flight instruction has to ride inside the leading prompt rather
    // than join the tail (see loop.cpp's max-rounds note).
    bool append_system_note(std::string_view note);

  private:
    std::vector<Message> messages_;
};

// JSON bridge stays out of the header so consumers need not pull in nlohmann.
std::string chat_to_json(const Chat& chat);
// Fails closed: malformed input, non-array root, or unknown role values
// return nullopt with *error set (no silent drops, design 007 section 5.5).
std::optional<Chat> chat_from_json(std::string_view text, std::string* error);

// 015 (design 015 §4C), upgraded by 017 (design 017 §2.2): build the
// summary request for /compact. Keeps the leading System message (if
// any) and adds ONE User message: a structured handoff instruction
// (opencode discipline + Zed Pitfalls) plus a bounded transcript of the
// history (each message capped at 1500 chars; over 60000 chars total the
// middle is dropped, head and tail kept). When previous_summary is non-
// empty it is carried in <previous-summary> tags with merge instructions
// (iterative compaction; newer history wins, stale info may be dropped).
// Pure + test-visible; the caller sends it through a normal completion
// WITHOUT tools.
Chat build_compact_request(const Chat& history, std::string_view previous_summary = "");

} // namespace mini_agent
