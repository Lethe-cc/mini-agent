// 028 (file attachments): the content-sniffing loader that routes a user-
// pointed file to one of three outcomes -- 026 image channel, inline UTF-8
// text block, or a fail-closed binary/encoding refusal. Pure: no network, no
// terminal state. Unit-tested via agent_test (test_file_attachments).
#include "mini_agent/file.hpp"

#include <algorithm>
#include <fstream>

#include "mini_agent/tools.hpp" // resolve_within_workspace (shared ADR 007 boundary)

namespace mini_agent {
namespace {

// Whitespace controls a text file may legitimately carry; every other C0
// byte (and NUL) marks a binary payload we refuse rather than inline.
bool is_text_control(unsigned char c) noexcept {
    return c == '\t' || c == '\n' || c == '\v' || c == '\f' || c == '\r';
}

// NUL or any non-whitespace C0 control byte anywhere in the kept bytes ->
// treat as binary (design 028 §4.2). The image branch is already diverted
// before this runs, so this is the "other binary" reject path.
bool has_binary_control(std::string_view text) {
    for (const char ch : text) {
        const unsigned char c = static_cast<unsigned char>(ch);
        if (c < 0x20 && !is_text_control(c))
            return true;
    }
    return false;
}

// Relative display path against the workspace root (best effort: an absolute
// outside path stays absolute -- it only labels UI rows / the block header).
// Mirrors image.cpp's local helper (kept private there).
std::string display_for(const std::filesystem::path& root, const std::filesystem::path& file) {
    std::error_code ec;
    const auto rel = std::filesystem::relative(file, root, ec);
    if (!ec && !rel.empty() && rel.native().rfind("..", 0) != 0)
        return rel.string();
    return file.string();
}

// The truncation marker (design 028 §4.3). Deliberately NOT the 008 §5.2
// `\n[... output truncated ...]\n` that cap_tool_output / BoundedOutputSink
// pin byte-identically: an attachment block must name HOW MANY bytes were
// dropped and point at read_file, because the model otherwise "insists it
// never got the file" (survey §5 CC lesson). This is the intentional third
// marker variant; see the design note in 028 §4.3/Q5.
std::string truncation_marker(std::size_t omitted, bool head_only) {
    if (head_only || omitted == 0)
        return "\n[... truncated · use read_file for the full file ...]\n";
    return "\n[... truncated: " + std::to_string(omitted) +
           " bytes omitted · use read_file for the full file ...]\n";
}

// Reads the first `count` bytes from an open stream starting at `pos`.
// Returns exactly what was available (may be shorter near EOF). Never seeks
// past the end and never buffers more than the caller's `count`.
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
std::string read_span(std::ifstream& stream, std::streamoff pos, std::size_t count) {
    std::string out;
    if (count == 0)
        return out;
    stream.clear();
    stream.seekg(pos, std::ios::beg);
    if (!stream)
        return out;
    out.resize(count);
    stream.read(out.data(), static_cast<std::streamsize>(count));
    std::streamsize got = stream.gcount();
    if (got < 0)
        got = 0;
    out.resize(static_cast<std::size_t>(got));
    return out;
}

} // namespace

bool is_valid_utf8(std::string_view bytes) {
    std::size_t i = 0;
    const std::size_t n = bytes.size();
    while (i < n) {
        const unsigned char lead = static_cast<unsigned char>(bytes[i]);
        std::size_t len;
        unsigned char lower = 0x80, upper = 0xBF; // continuation range default
        if (lead < 0x80) {
            ++i;
            continue;
        } else if (lead >= 0xC2 && lead <= 0xDF) {
            len = 2;
        } else if (lead >= 0xE0 && lead <= 0xEF) {
            len = 3;
            // E0 must not encode an overlong 2-byte form; ED forbids surrogates.
            if (lead == 0xE0)
                lower = 0xA0;
            else if (lead == 0xED)
                upper = 0x9F;
        } else if (lead >= 0xF0 && lead <= 0xF4) {
            len = 4;
            if (lead == 0xF0)
                lower = 0x90; // reject overlong 3-byte
            else if (lead == 0xF4)
                upper = 0x8F; // reject > U+10FFFF
        } else {
            return false; // C0/C1, lone 0x80-0xBF, or F5-FF
        }
        if (i + len > n)
            return false; // truncated sequence
        for (std::size_t k = 1; k < len; ++k) {
            const unsigned char cont = static_cast<unsigned char>(bytes[i + k]);
            if (k == 1 && (cont < lower || cont > upper))
                return false;
            if (k > 1 && (cont < 0x80 || cont > 0xBF))
                return false;
        }
        i += len;
    }
    return true;
}

std::size_t utf8_boundary_back(std::string_view text, std::size_t offset) {
    if (offset >= text.size())
        return text.size();
    // Walk back over continuation bytes, then drop the lead byte if its full
    // sequence would extend past `offset` (i.e. the head cut split a sequence).
    std::size_t i = offset;
    while (i > 0 && (static_cast<unsigned char>(text[i]) & 0xC0) == 0x80)
        --i;
    if (i == 0)
        return offset; // all continuation / start: keep as-is
    // `i` now points at a lead byte (or offset==size). Determine its length
    // and keep it only if the whole sequence fits within `offset`.
    const unsigned char lead = static_cast<unsigned char>(text[i]);
    std::size_t len = 1;
    if ((lead & 0xE0) == 0xC0)
        len = 2;
    else if ((lead & 0xF0) == 0xE0)
        len = 3;
    else if ((lead & 0xF8) == 0xF0)
        len = 4;
    return (i + len <= offset) ? offset : i;
}

std::size_t utf8_boundary_forward(std::string_view text, std::size_t offset) {
    if (offset >= text.size())
        return offset;
    while (offset < text.size() &&
           (static_cast<unsigned char>(text[offset]) & 0xC0) == 0x80)
        ++offset;
    return offset;
}

std::optional<FileAttachment> load_file_attachment(const std::filesystem::path& root,
                                                   std::string_view raw, std::string* error) {
    auto fail = [&](const std::string& why) -> std::optional<FileAttachment> {
        if (error)
            *error = why;
        return std::nullopt;
    };
    if (raw.empty())
        return fail("empty file path");

    std::filesystem::path resolved;
    std::string boundary_error;
    if (!resolve_within_workspace(root, raw, &resolved, &boundary_error))
        return fail(std::string(raw) + ": " + boundary_error);

    std::error_code ec;
    if (!std::filesystem::is_regular_file(resolved, ec))
        return fail(resolved.string() + ": not a regular file");

    std::ifstream stream(resolved, std::ios::binary);
    if (!stream)
        return fail(resolved.string() + ": cannot open");

    // One cap+1 probe (026 read discipline: never buffer more than the limit).
    // gcount <= cap => the whole file is in hand; gcount == cap+1 => oversized.
    // `read_span` never seeks/allocates beyond the requested count.
    constexpr std::size_t kProbe = kMaxFileBytes + 1;
    const std::string probe = read_span(stream, 0, kProbe);
    const bool oversized = probe.size() > kMaxFileBytes;
    const std::string_view head = probe; // bytes [0, min(total, cap+1))
    if (head.empty()) {
        // Empty skip (Q3). Decide from the BYTES, not file_size(): a regular
        // pseudo-file can stat 0 yet yield content, and a real empty file is
        // content-free either way. Empty error = "skip", not "failure".
        return std::nullopt;
    }

    // Branch on the header magic alone (16 bytes carry every supported image
    // signature), so an oversized image keeps its OWN 4 MiB budget instead of
    // being truncated to 64 KiB. Same lesson as 026's image_gate: the text cap
    // must never pre-empt the image channel.
    if (!sniff_image_media_type(head.substr(0, 16)).empty()) {
        auto image = load_image_attachment(root, raw, kMaxImageBytes, error);
        if (!image)
            return std::nullopt; // image too large / unreadable: 026 message
        FileAttachment out;
        out.display_path = image->display_path;
        out.is_image = true;
        out.image = std::move(*image);
        return out;
    }

    if (has_binary_control(head))
        return fail(resolved.string() + ": binary file; use read_file/run_bash");

    FileAttachment out;
    out.display_path = display_for(root, resolved);

    if (!oversized) {
        // Whole file fits the cap: verbatim, no marker.
        if (!is_valid_utf8(head))
            return fail(resolved.string() + ": not valid UTF-8; convert first");
        out.text.assign(head);
        return out;
    }

    // Oversized text: head + tail (Q5 method ①). file_size() is only a HINT
    // for the seek; `omitted` is validated against bytes we actually kept so a
    // concurrent shrink cannot mint a bogus N. The two windows are sized so
    // head + marker + tail stays within kMaxFileBytes (design 028 §8 pins the
    // whole block at <= the cap): the marker gets a reserved budget, the rest
    // splits evenly.
    constexpr std::size_t kMarkerBudget = 128; // "[... truncated: NNNNNN bytes omitted ...]" + slack
    const std::size_t content_budget = kMaxFileBytes - kMarkerBudget;
    const std::size_t head_window = content_budget / 2;
    const std::size_t tail_window = content_budget - head_window;

    // Back the head off to a clean UTF-8 boundary before we splice the marker
    // (a cut inside a multi-byte sequence survives as a lone fragment that
    // crash dump() deep in the turn -- the exact failure §4.2 validates against).
    const std::size_t head_cut = utf8_boundary_back(head, head_window);
    std::string kept_head(head.substr(0, head_cut));
    if (!is_valid_utf8(kept_head))
        return fail(resolved.string() + ": not valid UTF-8; convert first");

    // A tail is only meaningful when stat succeeds (the probe already proved
    // total > cap > content_budget, so the windows never overlap in practice;
    // the guard still catches a shrink race by clearing the tail).
    std::string tail;
    const std::size_t total = std::filesystem::file_size(resolved, ec);
    if (!ec && total > kept_head.size() + tail_window) {
        tail = read_span(stream, static_cast<std::streamoff>(total - tail_window), tail_window);
        // A seek can land mid-sequence: drop leading continuation bytes so the
        // tail starts on a boundary.
        const std::size_t start = utf8_boundary_forward(tail, 0);
        if (start >= tail.size())
            tail.clear();
        else if (start > 0)
            tail.erase(0, start);
        if (!tail.empty() && !is_valid_utf8(tail))
            tail.clear(); // bad bytes at the tail: degrade to head-only
    }

    out.head_only = tail.empty();
    // Bytes dropped = the gap between the two kept windows (or, head-only,
    // everything past the kept head). Both are <= the true omitted span when
    // stat lied, so the marker never overstates what is missing.
    out.truncated_bytes =
        total >= kept_head.size() + tail.size() ? total - kept_head.size() - tail.size() : 0;
    out.text = std::move(kept_head);
    out.text += truncation_marker(out.truncated_bytes, out.head_only);
    out.text += tail;
    return out;
}

std::optional<std::vector<FileAttachment>>
load_file_attachments(const std::filesystem::path& root, const std::vector<std::string>& paths,
                      std::size_t max_files, std::string* error,
                      std::vector<std::string>* skipped_empty) {
    auto fail = [&](const std::string& why) -> std::optional<std::vector<FileAttachment>> {
        if (error)
            *error = why;
        return std::nullopt;
    };
    if (paths.empty())
        return std::vector<FileAttachment>{};
    if (paths.size() > max_files) {
        return fail("too many files: " + std::to_string(paths.size()) + " given, at most " +
                    std::to_string(max_files) + " per turn");
    }
    std::vector<std::string> problems;
    std::vector<std::string> empties;
    std::vector<FileAttachment> loaded;
    std::size_t text_total = 0;
    for (const auto& path : paths) {
        std::string one_error;
        auto attachment = load_file_attachment(root, path, &one_error);
        if (!attachment) {
            if (one_error.empty()) {
                empties.push_back(path); // empty-file skip (Q3): not a problem
                continue;
            }
            problems.push_back(one_error);
            continue;
        }
        // Text budget: images ride the 026 turn budget separately, so only
        // inlined text counts toward kMaxFileTurnBytes.
        if (!attachment->is_image && text_total + attachment->text.size() > kMaxFileTurnBytes) {
            problems.push_back(path + ": turn text budget exceeded (" +
                               format_byte_size(kMaxFileTurnBytes) + " per turn)");
            continue;
        }
        if (!attachment->is_image)
            text_total += attachment->text.size();
        loaded.push_back(std::move(*attachment));
    }
    if (!problems.empty()) {
        std::string joined;
        for (const auto& problem : problems) {
            if (!joined.empty())
                joined += "; ";
            joined += problem;
        }
        return fail(joined);
    }
    if (skipped_empty)
        *skipped_empty = std::move(empties);
    return loaded;
}

std::string build_file_block(const FileAttachment& attachment) {
    if (attachment.is_image)
        return {}; // images never inline (they ride the 026 marker/parts path)
    std::string out = "<file path=\"" + attachment.display_path + "\">\n";
    out += attachment.text;
    if (!out.empty() && out.back() != '\n')
        out.push_back('\n');
    out += "</file>";
    return out;
}

std::string file_summary_line(const FileAttachment& attachment) {
    if (attachment.is_image)
        return image_summary_line(attachment.display_path, attachment.image.media_type,
                                  attachment.image.raw_bytes);
    std::string out = "[file] ";
    out += attachment.display_path.empty() ? std::string("(unnamed)") : attachment.display_path;
    out += " · text · " + format_byte_size(attachment.text.size());
    if (attachment.truncated_bytes)
        out += " (truncated)";
    return out;
}

void append_file_blocks(Message* message, const std::vector<std::string>& blocks) {
    if (message == nullptr)
        return;
    for (const auto& block : blocks) {
        if (block.empty())
            continue;
        if (!message->content.empty())
            message->content.push_back('\n');
        message->content += block;
    }
}

void attach_files(Message* message, std::vector<FileAttachment> attachments) {
    if (message == nullptr || attachments.empty())
        return;
    // Deterministic order (matches how run_turn wires a turn): image marker
    // lines first via 026's attach_images, then inline text blocks in argument
    // order -- both funnel through append_file_blocks so the placement rule
    // has exactly one owner.
    std::vector<ImageAttachment> images;
    std::vector<std::string> blocks;
    for (auto& attachment : attachments) {
        if (attachment.is_image)
            images.push_back(std::move(attachment.image));
        else
            blocks.push_back(build_file_block(attachment));
    }
    if (!images.empty())
        attach_images(message, std::move(images));
    append_file_blocks(message, blocks);
}

bool file_stage_fits(const std::vector<FileAttachment>& already_staged,
                     const FileAttachment& candidate, std::string* error) {
    // Text-file mirror of image_stage_fits: the per-turn count + total bytes
    // gates applied over accumulated staging plus this candidate. Only the NEW
    // addition can tip the total, and the refusal says so with the way out
    // (/attach clear or a smaller file). Row-width bounded (007 §5.6).
    if (already_staged.size() + 1 > kMaxFilesPerTurn) {
        if (error)
            *error = "at most " + std::to_string(kMaxFilesPerTurn) +
                     " files per message are already staged · /attach clear to restart";
        return false;
    }
    std::size_t total = candidate.text.size();
    for (const auto& staged : already_staged)
        total += staged.text.size();
    if (total > kMaxFileTurnBytes) {
        if (error)
            *error = "staged files would total " + format_byte_size(total) + " > " +
                     format_byte_size(kMaxFileTurnBytes) + " · /attach clear or a smaller file";
        return false;
    }
    return true;
}

FileAttachmentSplit split_file_attachments(std::vector<FileAttachment> attachments) {
    FileAttachmentSplit split;
    for (auto& attachment : attachments) {
        if (attachment.is_image)
            split.images.push_back(std::move(attachment.image));
        else
            split.blocks.push_back(build_file_block(attachment));
    }
    return split;
}

} // namespace mini_agent
