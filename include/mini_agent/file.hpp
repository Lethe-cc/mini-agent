#pragma once

#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "mini_agent/chat.hpp"
#include "mini_agent/image.hpp" // ImageAttachment (026 channel reuse)

namespace mini_agent {

// 028 (file attachments): ONE user-explicit, no-tool-approval, one-shot
// channel for handing a file's bytes to the model. `ask --file PATH` /
// `@PATH` and the TUI `/attach <path>` route through the loaders here.
// Content sniffing (never the file name -- the user/model controls that)
// diverts each path to one of three outcomes:
//   - an image   -> the 026 ImagePart channel (no new wire logic);
//   - valid UTF-8 -> a `<file path="...">...</file>` block INLINED into the
//                    message body (content stays a string: zero wire, zero
//                    schema, zero Provider change -- the whole point);
//   - anything else (NUL / bad UTF-8) -> a fail-closed refusal that names
//                    the way out (read_file / run_bash / iconv).
// Pure helpers: no network, no terminal state. Unit-tested via agent_test.

// Format/size gates (design 028 §4/§10 Q2, maintainer-approved 2026-12-30).
// kMaxFileBytes == FileToolsConfig::read_limit_bytes on purpose: the two
// "show a file to the model" paths share one per-file cap. The per-turn
// text-file count (8) is deliberately looser than the image count (4): each
// text file is 64 KiB-capped and the turn total is 256 KiB-bounded, so it is
// not comparable to a per-image 4 MiB payload. Storage-protocol constants,
// not user-configurable (same discipline as image.hpp).
inline constexpr std::size_t kMaxFileBytes = 64u * 1024u;
inline constexpr std::size_t kMaxFilesPerTurn = 8u;
inline constexpr std::size_t kMaxFileTurnBytes = 256u * 1024u;

// One loaded attachment, already classified + budgeted. Exactly one of the
// text/image payloads is populated, flagged by `is_image`.
struct FileAttachment {
    std::string display_path;        // workspace-relative, for UI lines/logs
    bool is_image = false;           // sniff outcome
    std::string text;                // is_image == false: UTF-8 text, head+tail truncated
    std::size_t truncated_bytes = 0; // bytes omitted from `text` (0 = verbatim)
    bool head_only = false;          // truncation could not recover the tail (§4.3/Q5)
    ImageAttachment image;           // is_image == true: 026 load product, passthrough
};

// Reads, sniffs, validates and budgets ONE file. `raw` may be relative
// (resolved against `root`) or absolute; the resolved path must stay inside
// `root` (ADR 007 soft boundary, shared with the image loaders) and be a
// regular file. Gate order (design 028 §4.2): boundary -> regular file ->
// bounded read -> image sniff (-> 026 ImageAttachment) -> NUL/control binary
// reject -> UTF-8 reject -> empty (0 bytes read) skip -> text block.
// Fail-closed: nullopt + *error on any rejection. An EMPTY file returns
// nullopt with an EMPTY *error (the caller renders `empty · skipped`, Q3):
// this is a skip, not a failure, and the batch loader must not treat it as
// one. A directory is reported via a non-empty error (it is a mistake).
std::optional<FileAttachment> load_file_attachment(const std::filesystem::path& root,
                                                   std::string_view raw, std::string* error);

// Batch gate for one turn's --file / @PATH set (design 028 §5). Loads every
// path via load_file_attachment, applies the per-turn TEXT budgets (count <=
// kMaxFilesPerTurn, inlined bytes <= kMaxFileTurnBytes -- images ride their
// OWN 026 budget and are not counted here), skips empty files. Fail-closed
// as a group: any rejection aborts the whole set with *error listing EVERY
// problem (a partial attach would leave the user believing a file they
// pointed at was sent). On success returns the loaded attachments in
// argument order. Empty input is not an error. `skipped_empty` (optional)
// collects the paths that were SKIPPED for being empty (Q3) -- the caller
// echoes a `[file] ... empty · skipped` line for each, so a skip is never
// silent (design 028 §4.2/§4.4). Only written on success.
std::optional<std::vector<FileAttachment>>
load_file_attachments(const std::filesystem::path& root, const std::vector<std::string>& paths,
                      std::size_t max_files = kMaxFilesPerTurn, std::string* error = nullptr,
                      std::vector<std::string>* skipped_empty = nullptr);

// Assembles the model-visible `<file path="...">...</file>` block for a
// text attachment, including the truncation marker (with the exact omitted
// byte count when the tail was recovered, head-only wording otherwise).
// Images never produce a block (they ride attach_images). Pure.
std::string build_file_block(const FileAttachment& attachment);

// One-line, user-facing summary of an attachment (path/kind/size), NEVER the
// content. The empty-file skip reuses this shape with kind "empty".
std::string file_summary_line(const FileAttachment& attachment);

// Appends pre-built text blocks to a user message body IN ARGUMENT ORDER,
// each separated from what precedes by a newline. THE single place that owns
// "where a `<file>` block lands in the body" -- run_turn (via
// TurnOptions::file_blocks) and attach_files below both call it, so the CLI
// and the TUI cannot drift (026 §4 discipline).
void append_file_blocks(Message* message, const std::vector<std::string>& blocks);

// Convenience over the whole loaded set: routes image attachments through 026's
// attach_images, then appends the text blocks. Same ordering as run_turn (image
// marker lines first, then inline text). `attachments` taken by value (moved).
void attach_files(Message* message, std::vector<FileAttachment> attachments);

// The TUI stages ONE file per /attach call, so load_file_attachments alone
// cannot see the per-turn text total (mirrors image_stage_fits for 026):
// re-applies the SAME text gates (count <= kMaxFilesPerTurn, inlined bytes <=
// kMaxFileTurnBytes) over `already_staged + candidate`. Pure. Returns false +
// an actionable, row-width-bounded *error when the candidate would not fit.
bool file_stage_fits(const std::vector<FileAttachment>& already_staged,
                     const FileAttachment& candidate, std::string* error = nullptr);

// Splits a loaded attachment set into the two channels a turn carries, ready
// to assign straight onto TurnOptions (design 028 §5 "expand into texts +
// images, reuse the images vector, do not touch attach_images semantics"):
//   images -> options.images (unchanged 026 semantics, prune applies);
//   blocks -> options.file_blocks (build_file_block already applied).
// Order preserved within each list. THE one place a FileAttachment set becomes
// wire-bound material, so the CLI and the TUI cannot disagree.
struct FileAttachmentSplit {
    std::vector<ImageAttachment> images;
    std::vector<std::string> blocks;
};
FileAttachmentSplit split_file_attachments(std::vector<FileAttachment> attachments);

// Strict UTF-8 validation (design 028 §3, §4.2): a linear single-pass scan,
// fail-closed (rejects overlong encodings, surrogates D800-DFFF, > U+10FFFF,
// stray continuation bytes and truncation). Empty input is valid UTF-8.
// Exposed for unit tests; the loader calls it before anything is enqueued
// so nlohmann::dump() can never throw deep inside a turn.
bool is_valid_utf8(std::string_view bytes);

// Backs a byte offset UP to a UTF-8 boundary (never inside a multi-byte
// sequence) -- the head cut point. Truncation itself would otherwise mint a
// lone continuation fragment that dump() rejects (same failure the loader
// validates against). If the whole window is one codepoint (offset lands at
// 0 already) returns `offset` clamped to the last clean boundary. Pure.
std::size_t utf8_boundary_back(std::string_view text, std::size_t offset);

// Advances a byte offset UP to the next UTF-8 boundary -- the tail start
// point (a seek may land mid-sequence). Returns offset unchanged when it is
// already a lead byte or >= size. Pure.
std::size_t utf8_boundary_forward(std::string_view text, std::size_t offset);

} // namespace mini_agent
