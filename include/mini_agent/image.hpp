#pragma once

#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "mini_agent/chat.hpp"

namespace mini_agent {

// 026 (image input). Pure helpers: no network, no terminal state. Payload
// conversion (base64), format sniffing, the workspace-bounded attachment
// loader and the data-URL builder live here so the CLI, the TUI, the file
// tool and the request builder all share ONE rule set (the same discipline
// as ToolCall: storage is vendor-neutral, the Provider maps to the wire).

// Format gates (design 026 §4): the four formats every mainstream vision
// endpoint accepts, plus the per-image / per-turn byte budgets. Sizes are
// raw (pre-base64) bytes; base64 inflates them by ~4/3 on the wire.
// kMaxImageBytes follows the ~4 MiB a single gateway typically tolerates;
// kMaxImagesPerTurn and kMaxImageTurnBytes bound the whole request so an
// oversized body fails here with an actionable message instead of as an
// opaque HTTP 400 from the gateway.
inline constexpr std::size_t kMaxImageBytes = 4u * 1024u * 1024u;
inline constexpr std::size_t kMaxImagesPerTurn = 4u;
// Per-turn raw budget. Sized so base64 inflation stays inside the stored
// budget below (4 MiB raw -> ~5.3 MiB base64): an accepted turn's images
// always survive at least until the next turn, so the store gate never
// silently discloses what the CLI/TUI just promised to send.
inline constexpr std::size_t kMaxImageTurnBytes = 4u * 1024u * 1024u;
// Stored-history budget for image payloads, counted in BASE64 bytes (the
// form the session file holds). Must stay under SessionStore::kMaxFileBytes
// (10 MiB) or an image session would grow past the load cap and become
// unreadable -- the reason the ladder exists at all.
inline constexpr std::size_t kMaxImageSessionBytes = 6u * 1024u * 1024u;
// Coarse billed-size figure for the context estimate: gateways do not report
// per-image tokens in usage chunks, so one conservative constant is used
// (pi counts an image at 4800 chars ~= this many tokens; the reading is
// marked estimated with `~` wherever it is displayed).
inline constexpr long long kImageTokenEstimate = 1400;
// 026 D8: prefix of the synthetic User message the LOOP injects when it
// auto-attaches a tool-refused image mid-turn. ONE definition so the loop
// (builder), the TUI input-history seeds (which must skip these -- recalling
// them would dump marker text into the composer) and the export all agree on
// the literal. Stored like any user message (schema unchanged); only the
// recall/UI layer treats the prefix specially.
inline constexpr std::string_view kAutoAttachedMarker = "[auto-attached]";

// RFC 4648 base64, no line breaks. Pure.
std::string base64_encode(std::string_view bytes);
// Fail closed: nullopt on bad length, invalid characters or bad padding.
std::optional<std::string> base64_decode(std::string_view text);

// Sniffs the container from magic bytes (never from the file name, which
// the model/user controls). Returns "image/<...>" for png/jpeg/gif/webp,
// or empty string for anything else (including SVG, which no mainstream
// gateway accepts as an image part -- 026 §9).
std::string sniff_image_media_type(std::string_view bytes);

// One loaded attachment, ready to become an ImagePart.
struct ImageAttachment {
    std::string media_type;
    std::string data_b64;
    std::size_t raw_bytes = 0;
    std::string display_path; // workspace-relative, for UI lines/logs

    ImagePart to_part() const;
};

// Reads + validates one image file. `raw` may be relative (resolved against
// `root`) or absolute; the resolved path must stay inside `root` (ADR 007
// soft boundary, same rule as the file tools) and must be a regular file
// whose sniffed format is supported and whose size fits `max_bytes`.
// Fail closed: nullopt + *error describing the refusal (never a partial
// load). `max_bytes` 0 = kMaxImageBytes.
std::optional<ImageAttachment> load_image_attachment(const std::filesystem::path& root,
                                                     std::string_view raw,
                                                     std::size_t max_bytes = 0,
                                                     std::string* error = nullptr);

// Convenience for callers that already hold an in-memory buffer (a tool
// result read from disk): sniff + size gate + base64. Same fail-closed
// contract; `display_path` is only used for error text.
std::optional<ImageAttachment> encode_image_bytes(std::string_view bytes,
                                                  std::string_view display_path,
                                                  std::size_t max_bytes = 0,
                                                  std::string* error = nullptr);

// Batch gate for one turn's attachments, shared by CLI --image and the TUI
// /image command so the rules cannot drift (per-image cap, per-turn count,
// per-turn total). Fail-closed as a group: any refusal aborts the whole
// request with *error listing EVERY problem (a partial attach would leave
// the user believing an image they pointed at was sent). On success returns
// the loaded parts in argument order.
std::optional<std::vector<ImageAttachment>>
load_image_attachments(const std::filesystem::path& root, const std::vector<std::string>& paths,
                       std::size_t max_images = kMaxImagesPerTurn,
                       std::size_t max_bytes = kMaxImageBytes, std::string* error = nullptr);

// The TUI stages ONE image per /image call, so load_image_attachments alone
// cannot see the per-turn total: four separate 3.9 MiB stages would each
// pass and the send would then exceed kMaxImageTurnBytes -- the exact state
// the store gate promises never to silently disclose. This helper closes
// that hole: it re-applies the SAME turn gates (count + total raw bytes) to
// `already_staged + candidate` before a stage is accepted. Pure (no I/O) so
// unit tests and the dispatcher share one rule set. Returns false and sets
// *error to an actionable, row-width-bounded refusal ("staged images would
// total ... · /image clear ...") when the candidate would not fit.
bool image_stage_fits(const std::vector<ImageAttachment>& already_staged,
                      const ImageAttachment& candidate, std::string* error = nullptr);

// 026 D8 (mid-turn auto-attach): loads an image from an ALREADY-RESOLVED
// absolute path -- the shape the file tools' image_path_hint carries (the
// tool resolved it inside the workspace before refusing, so the boundary is
// already proven; re-resolving against an unknown root would be wrong
// here). Same read-with-cap discipline and fail-closed contract as
// load_image_attachment; display_path is the file name (no workspace root
// is in scope at the call site). Used by run_turn to inject the refused
// image into the SAME turn's next request.
std::optional<ImageAttachment> load_image_attachment_resolved(const std::filesystem::path& resolved,
                                                              std::size_t max_bytes = 0,
                                                              std::string* error = nullptr);

// OpenAI wire form: "data:<media_type>;base64,<payload>".
std::string image_data_url(const ImagePart& part);

// One-line, user-facing summary of an attachment (path/format/size), always
// WITHOUT the payload. Sanitized by callers that render it in the TUI.
std::string image_summary_line(std::string_view display_path, std::string_view media_type,
                               std::size_t raw_bytes);
// Same shape for an already-stored part (raw size derived from the payload).
std::string image_summary_line(const ImagePart& part);

// Human byte count for UI rows: "210 KiB" / "1.4 MiB" / raw below 1k.
std::string format_byte_size(std::size_t bytes);

// 027 M1 (vision capability, advisory): one-line warning when the models.dev
// catalog lists `model` as text-only (vision == 0). Returns empty for vision
// 1, unknown (-1) or an empty model id -- a catalog miss must never read as
// a refusal (026 §9 D5). Pure: callers do the catalog lookup themselves so
// assertions can run against the lookup_models_dev_tsv fixture seam.
std::string image_capability_warning(std::string_view model, int vision);

// Appends the model-visible "[attached image: ...]" marker lines to a user
// message body and pushes the parts -- ONE place builds that text so the
// CLI, the TUI and the file tool cannot drift apart. `content` may be
// empty (image-only message).
void attach_images(Message* message, std::vector<ImageAttachment> attachments);

// 026 §5: bound the image payloads a stored history carries -- the shape the
// loop applies at its commit boundary, so the live history (and therefore
// every later request and the session file) stays bounded without needing a
// separate request-side rule set. Two gates, newest-first protected:
//   1. keep_turns: only the `keep_turns` most recent User turns keep their
//      payloads (pi / Claude Code "last turn only": the model saw older
//      images already; re-sending megabytes every round trip is what
//      overflows the window);
//   2. byte_budget: within those, the oldest payloads are dropped until the
//      total fits `byte_budget` (0 = kMaxImageSessionBytes, chosen under
//      SessionStore::kMaxFileBytes so an image session stays loadable).
// Each dropped payload is replaced by a marker line in the message text (the
// model is told, never silently forgotten). Same pure shape as
// prune_tool_outputs: returns the rewritten history + the drop count; the
// caller swaps it in with Chat::replace.
struct ImagePruneResult {
    std::vector<Message> messages;
    std::size_t dropped = 0; // payloads removed
    std::size_t bytes_freed = 0;
};
ImagePruneResult prune_images(const std::vector<Message>& messages, std::size_t keep_turns,
                              std::size_t byte_budget = 0);

} // namespace mini_agent
