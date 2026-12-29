// 026 (image input): pure payload helpers + the workspace-bounded image
// loader. No network, no terminal state; unit-tested via agent_test.
#include "mini_agent/image.hpp"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <sstream>

#include "mini_agent/tools.hpp" // resolve_within_workspace (shared boundary rule)

namespace mini_agent {
namespace {

constexpr char kAlphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

// Reverse alphabet for decode; -1 marks a character outside the set.
int b64_value(unsigned char c) {
    if (c >= 'A' && c <= 'Z')
        return c - 'A';
    if (c >= 'a' && c <= 'z')
        return c - 'a' + 26;
    if (c >= '0' && c <= '9')
        return c - '0' + 52;
    if (c == '+')
        return 62;
    if (c == '/')
        return 63;
    return -1;
}

// Relative display path against the workspace root (best effort: an
// absolute outside path stays absolute -- it only labels UI rows).
std::string display_for(const std::filesystem::path& root, const std::filesystem::path& file) {
    std::error_code ec;
    const auto rel = std::filesystem::relative(file, root, ec);
    if (!ec && !rel.empty() && rel.native().rfind("..", 0) != 0)
        return rel.string();
    return file.string();
}

} // namespace

std::string base64_encode(std::string_view bytes) {
    std::string out;
    out.reserve(((bytes.size() + 2) / 3) * 4);
    std::size_t i = 0;
    while (i + 2 < bytes.size()) {
        const unsigned long long n = (static_cast<unsigned char>(bytes[i]) << 16) |
                                     (static_cast<unsigned char>(bytes[i + 1]) << 8) |
                                     static_cast<unsigned char>(bytes[i + 2]);
        out.push_back(kAlphabet[(n >> 18) & 63]);
        out.push_back(kAlphabet[(n >> 12) & 63]);
        out.push_back(kAlphabet[(n >> 6) & 63]);
        out.push_back(kAlphabet[n & 63]);
        i += 3;
    }
    const std::size_t rest = bytes.size() - i;
    if (rest == 1) {
        const unsigned long long n = static_cast<unsigned char>(bytes[i]) << 16;
        out.push_back(kAlphabet[(n >> 18) & 63]);
        out.push_back(kAlphabet[(n >> 12) & 63]);
        out.append("==");
    } else if (rest == 2) {
        const unsigned long long n = (static_cast<unsigned char>(bytes[i]) << 16) |
                                     (static_cast<unsigned char>(bytes[i + 1]) << 8);
        out.push_back(kAlphabet[(n >> 18) & 63]);
        out.push_back(kAlphabet[(n >> 12) & 63]);
        out.push_back(kAlphabet[(n >> 6) & 63]);
        out.push_back('=');
    }
    return out;
}

std::optional<std::string> base64_decode(std::string_view text) {
    if (text.empty())
        return std::string();
    if (text.size() % 4 != 0)
        return std::nullopt;
    std::size_t padding = 0;
    while (padding < 2 && text[text.size() - 1 - padding] == '=')
        ++padding;
    std::string out;
    out.reserve(text.size() / 4 * 3);
    for (std::size_t i = 0; i < text.size(); i += 4) {
        const bool last_group = i + 4 == text.size();
        unsigned long long group = 0;
        for (std::size_t j = 0; j < 4; ++j) {
            const char c = text[i + j];
            int value = 0;
            if (c == '=') {
                // Padding belongs to the trailing positions of the final
                // group only; anything else ("A=BC", "=AAA", a middle
                // group's '=') is malformed input, not a surprise to
                // tolerate.
                if (!last_group || j < 2)
                    return std::nullopt;
                for (std::size_t k = j; k < 4; ++k) {
                    if (text[i + k] != '=')
                        return std::nullopt;
                }
            } else {
                value = b64_value(static_cast<unsigned char>(c));
                if (value < 0)
                    return std::nullopt;
            }
            group = (group << 6) | static_cast<unsigned long long>(value);
        }
        out.push_back(static_cast<char>((group >> 16) & 0xFF));
        out.push_back(static_cast<char>((group >> 8) & 0xFF));
        out.push_back(static_cast<char>(group & 0xFF));
    }
    out.resize(out.size() - padding);
    return out;
}

std::string sniff_image_media_type(std::string_view bytes) {
    auto at = [&](std::size_t i) {
        return i < bytes.size() ? static_cast<unsigned char>(bytes[i]) : 0;
    };
    if (bytes.size() >= 8 && at(0) == 0x89 && at(1) == 'P' && at(2) == 'N' && at(3) == 'G' &&
        at(4) == 0x0D && at(5) == 0x0A && at(6) == 0x1A && at(7) == 0x0A)
        return "image/png";
    if (bytes.size() >= 3 && at(0) == 0xFF && at(1) == 0xD8 && at(2) == 0xFF)
        return "image/jpeg";
    if (bytes.size() >= 6 && at(0) == 'G' && at(1) == 'I' && at(2) == 'F' && at(3) == '8' &&
        (at(4) == '7' || at(4) == '9') && at(5) == 'a')
        return "image/gif";
    // RIFF....WEBP (VP8/VP8L/VP8X lossless variants all share the wrapper).
    if (bytes.size() >= 12 && bytes.compare(0, 4, "RIFF") == 0 && bytes.compare(8, 4, "WEBP") == 0)
        return "image/webp";
    return {};
}

ImagePart ImageAttachment::to_part() const {
    ImagePart part;
    part.media_type = media_type;
    part.data_b64 = data_b64;
    return part;
}

std::optional<ImageAttachment> encode_image_bytes(std::string_view bytes,
                                                  std::string_view display_path,
                                                  std::size_t max_bytes, std::string* error) {
    auto fail = [&](const std::string& why) -> std::optional<ImageAttachment> {
        if (error)
            *error = why;
        return std::nullopt;
    };
    if (bytes.empty())
        return fail(std::string(display_path) + ": empty file");
    const std::size_t cap = max_bytes ? max_bytes : kMaxImageBytes;
    if (bytes.size() > cap) {
        return fail(std::string(display_path) + ": image too large (" +
                    format_byte_size(bytes.size()) + " > " + format_byte_size(cap) + " limit)");
    }
    auto media = sniff_image_media_type(bytes);
    if (media.empty()) {
        return fail(std::string(display_path) +
                    ": not a supported image (png/jpeg/gif/webp, sniffed from content)");
    }
    ImageAttachment attachment;
    attachment.media_type = std::move(media);
    attachment.raw_bytes = bytes.size();
    attachment.display_path = std::string(display_path);
    attachment.data_b64 = base64_encode(bytes);
    return attachment;
}

namespace {
// Capped binary read shared by both loaders: streams in 64 KiB chunks and
// refuses as soon as the accumulated size would exceed `cap` (never buffers
// more than the limit, same discipline as read_file_bytes). Internal
// linkage: not part of the image.hpp contract.
std::optional<std::string> read_capped_bytes(const std::filesystem::path& file, std::size_t cap,
                                             std::string* error) {
    auto fail = [&](const std::string& why) -> std::optional<std::string> {
        if (error)
            *error = why;
        return std::nullopt;
    };
    std::ifstream stream(file, std::ios::binary);
    if (!stream)
        return fail(file.string() + ": cannot open");
    std::string buffer;
    // NOLINTNEXTLINE(bugprone-implicit-widening-of-multiplication-result)
    buffer.reserve(64u * 1024u);
    char chunk[65536];
    for (;;) {
        stream.read(chunk, static_cast<std::streamsize>(sizeof(chunk)));
        const std::streamsize got = stream.gcount();
        if (got > 0) {
            if (buffer.size() + static_cast<std::size_t>(got) > cap) {
                return fail(file.string() + ": image too large (> " + format_byte_size(cap) +
                            " limit)");
            }
            buffer.append(chunk, static_cast<std::size_t>(got));
        }
        if (got < static_cast<std::streamsize>(sizeof(chunk)))
            break;
    }
    return buffer;
}
} // namespace

std::optional<ImageAttachment> load_image_attachment_resolved(const std::filesystem::path& resolved,
                                                              std::size_t max_bytes,
                                                              std::string* error) {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(resolved, ec)) {
        if (error)
            *error = resolved.string() + ": not a regular file";
        return std::nullopt;
    }
    const std::size_t cap = max_bytes ? max_bytes : kMaxImageBytes;
    auto bytes = read_capped_bytes(resolved, cap, error);
    if (!bytes)
        return std::nullopt;
    auto attachment = encode_image_bytes(*bytes, resolved.filename().string(), cap, error);
    if (!attachment && error && error->empty())
        *error = resolved.string() + ": not a supported image";
    return attachment;
}

std::optional<ImageAttachment> load_image_attachment(const std::filesystem::path& root,
                                                     std::string_view raw, std::size_t max_bytes,
                                                     std::string* error) {
    auto fail = [&](const std::string& why) -> std::optional<ImageAttachment> {
        if (error)
            *error = why;
        return std::nullopt;
    };
    if (raw.empty())
        return fail("empty image path");
    std::filesystem::path resolved;
    std::string boundary_error;
    if (!resolve_within_workspace(root, raw, &resolved, &boundary_error))
        return fail(raw.empty() ? std::string("image: ") + boundary_error
                                : std::string(raw) + ": " + boundary_error);
    std::error_code ec;
    if (!std::filesystem::is_regular_file(resolved, ec))
        return fail(resolved.string() + ": not a regular file");
    const std::size_t cap = max_bytes ? max_bytes : kMaxImageBytes;
    auto bytes = read_capped_bytes(resolved, cap, error);
    if (!bytes)
        return std::nullopt;
    auto attachment = encode_image_bytes(*bytes, display_for(root, resolved), cap, error);
    if (!attachment && error && error->empty())
        *error = resolved.string() + ": not a supported image";
    return attachment;
}

// max_images counts attachments, max_bytes caps one raw image: distinct
// units behind one adjacent std::size_t pair, order fixed at every call site.
// NOLINTBEGIN(bugprone-easily-swappable-parameters)
std::optional<std::vector<ImageAttachment>>
load_image_attachments(const std::filesystem::path& root, const std::vector<std::string>& paths,
                       std::size_t max_images, std::size_t max_bytes, std::string* error) {
    // NOLINTEND(bugprone-easily-swappable-parameters)
    auto fail = [&](const std::string& why) -> std::optional<std::vector<ImageAttachment>> {
        if (error)
            *error = why;
        return std::nullopt;
    };
    if (paths.empty())
        return std::vector<ImageAttachment>{};
    if (paths.size() > max_images) {
        return fail("too many images: " + std::to_string(paths.size()) + " given, at most " +
                    std::to_string(max_images) + " per turn");
    }
    std::vector<std::string> problems;
    std::vector<ImageAttachment> loaded;
    std::size_t total = 0;
    for (const auto& path : paths) {
        std::string one_error;
        auto attachment = load_image_attachment(root, path, max_bytes, &one_error);
        if (!attachment) {
            problems.push_back(one_error.empty() ? path + ": unreadable" : one_error);
            continue;
        }
        if (total + attachment->raw_bytes > kMaxImageTurnBytes) {
            problems.push_back(path + ": turn image budget exceeded (" +
                               format_byte_size(kMaxImageTurnBytes) + " per turn)");
            continue;
        }
        total += attachment->raw_bytes;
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
    return loaded;
}

bool image_stage_fits(const std::vector<ImageAttachment>& already_staged,
                      const ImageAttachment& candidate, std::string* error) {
    // Same two turn gates as load_image_attachments, evaluated over the
    // staging the user already accumulated plus this candidate. A file
    // already staged is never blamed for a later stage: only the NEW
    // addition can tip the total over, and the refusal says so with the
    // way out (/image clear or a smaller file).
    if (already_staged.size() + 1 > kMaxImagesPerTurn) {
        if (error)
            *error = "at most " + std::to_string(kMaxImagesPerTurn) +
                     " images per message are already staged · /image clear to restart";
        return false;
    }
    std::size_t total = candidate.raw_bytes;
    for (const auto& staged : already_staged)
        total += staged.raw_bytes;
    if (total > kMaxImageTurnBytes) {
        if (error)
            // Short on purpose (007 §5.6 rule): TUI rows truncate at the
            // terminal width, so the limit and the way out must land inside
            // one 80-col row.
            *error = "staged images would total " + format_byte_size(total) + " > " +
                     format_byte_size(kMaxImageTurnBytes) + " · /image clear or a smaller file";
        return false;
    }
    return true;
}

std::string image_data_url(const ImagePart& part) {
    return "data:" + part.media_type + ";base64," + part.data_b64;
}

std::string format_byte_size(std::size_t bytes) {
    auto one_decimal = [](std::size_t value, std::size_t unit) {
        // value/unit with one decimal, no trailing ".0".
        const std::size_t whole = value / unit;
        const std::size_t tenth = (value % unit) * 10 / unit;
        std::ostringstream out;
        out << whole;
        if (tenth)
            out << '.' << tenth;
        return out.str();
    };
    if (bytes < 1024)
        return std::to_string(bytes) + " B";
    // NOLINTBEGIN(bugprone-implicit-widening-of-multiplication-result)
    // Unsigned literal sizes below are exact power-of-two units; the
    // implicit widening to size_t is the intent, not a truncation risk.
    if (bytes < 1024u * 1024u)
        return one_decimal(bytes, 1024) + " KiB";
    if (bytes < 1024u * 1024u * 1024u)
        return one_decimal(bytes, 1024u * 1024u) + " MiB";
    return one_decimal(bytes, 1024u * 1024u * 1024u) + " GiB";
    // NOLINTEND(bugprone-implicit-widening-of-multiplication-result)
}

// NOLINTBEGIN(bugprone-easily-swappable-parameters) display_path/media_type
// and keep_turns/byte_budget are positionally distinct by contract; the
// shared-type adjacency check flags them as a class, not as real hazards.
std::string image_summary_line(std::string_view display_path, std::string_view media_type,
                               std::size_t raw_bytes) {
    std::string format(media_type);
    const auto slash = format.find('/');
    if (slash != std::string::npos)
        format = format.substr(slash + 1);
    if (format.empty())
        format = "image";
    std::string out = "[image] ";
    out += display_path.empty() ? std::string("(unnamed)") : std::string(display_path);
    out += " · " + format + " · " + format_byte_size(raw_bytes);
    return out;
}

std::string image_summary_line(const ImagePart& part) {
    // raw bytes = decoded length of the payload (3/4 minus padding).
    std::size_t raw = part.data_b64.size() / 4 * 3;
    const std::size_t padding = !part.data_b64.empty() && part.data_b64.back() == '=' ? 1 : 0;
    const std::size_t padding2 =
        part.data_b64.size() >= 2 && part.data_b64[part.data_b64.size() - 2] == '=' ? 1 : 0;
    if (raw >= padding + padding2)
        raw -= padding + padding2;
    return image_summary_line(std::string_view(), part.media_type, raw);
}
// NOLINTEND(bugprone-easily-swappable-parameters)

std::string image_capability_warning(std::string_view model, int vision) {
    if (vision != 0 || model.empty())
        return {};
    // Advisory wording on purpose: the catalog can lag the gateway, so this
    // warns about a possible rejection instead of refusing the attachment.
    return "model \"" + std::string(model) +
           "\" is listed as text-only by the models.dev catalog; "
           "the gateway may reject this image";
}

void attach_images(Message* message, std::vector<ImageAttachment> attachments) {
    if (message == nullptr || attachments.empty())
        return;
    for (std::size_t i = 0; i < attachments.size(); ++i) {
        const auto& attachment = attachments[i];
        // A data-URL text part would be truncated by gateways (OpenAI caps
        // text at ~56 KB), so the text record carries only a marker line:
        // the transcript, /context and /compact keep working unchanged.
        if (!message->content.empty())
            message->content.push_back('\n');
        message->content += image_summary_line(attachment.display_path, attachment.media_type,
                                               attachment.raw_bytes);
        message->images.push_back(attachment.to_part());
    }
}

// keep_turns selects a turn window, byte_budget a size cap: distinct units,
// position fixed by the two documented gates.
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
ImagePruneResult prune_images(const std::vector<Message>& messages, std::size_t keep_turns,
                              std::size_t byte_budget) {
    ImagePruneResult result;
    result.messages = messages;
    const std::size_t budget = byte_budget ? byte_budget : kMaxImageSessionBytes;

    // Marker + accounting for one removed payload.
    auto note_drop = [&](Message& message, const ImagePart& part) {
        if (!message.content.empty())
            message.content.push_back('\n');
        // The model is told the payload is gone: the transcript keeps a
        // marker instead of a silent hole (007 5.5 fail-closed spirit).
        message.content += image_summary_line(part) + " (dropped from context)";
        result.bytes_freed += part.data_b64.size();
        ++result.dropped;
    };

    // Gate 1: the protected window starts at the keep_turns-th User message
    // counted from the tail; everything before it loses all payloads.
    // keep_turns 0 protects nothing (payloads never outlive their turn);
    // fewer User turns than keep_turns protects the whole history.
    std::size_t cut = result.messages.size();
    std::size_t turns = 0;
    for (std::size_t i = result.messages.size(); i-- > 0;) {
        if (result.messages[i].role != Role::User)
            continue;
        ++turns;
        if (turns == keep_turns) {
            cut = i;
            break;
        }
    }
    if (keep_turns && turns < keep_turns)
        cut = 0;
    for (std::size_t i = 0; i < cut; ++i) {
        Message& message = result.messages[i];
        for (const auto& part : message.images)
            note_drop(message, part);
        message.images.clear();
    }

    // Gate 2: inside the window, the OLDEST payloads go first until the
    // total fits the budget (the newest attachment is the one the user most
    // likely still means).
    std::size_t held = 0;
    for (std::size_t i = cut; i < result.messages.size(); ++i) {
        for (const auto& part : result.messages[i].images)
            held += part.data_b64.size();
    }
    for (std::size_t i = cut; i < result.messages.size() && held > budget; ++i) {
        Message& message = result.messages[i];
        while (!message.images.empty() && held > budget) {
            held -= message.images.front().data_b64.size();
            note_drop(message, message.images.front());
            message.images.erase(message.images.begin());
        }
    }
    return result;
}

} // namespace mini_agent
