#include "ChatMedia.h"

#include <glib.h>
#include <libxml/xmlreader.h>
#include <nlohmann/json.hpp>
#include <algorithm>
#include <array>
#include <fstream>
#include <mutex>

namespace monkeybyte::media {
namespace fs = std::filesystem;
using nlohmann::json;

namespace {
constexpr size_t MiB = 1024 * 1024;
constexpr size_t max_encoded = 16 * MiB;
constexpr size_t max_previews = 8;

std::string field(const json& obj, const char* name) {
    auto it = obj.find(name);
    return it != obj.end() && it->is_string() ? it->get<std::string>() : "";
}

std::string digest(std::string_view bytes) {
    auto* hex = g_compute_checksum_for_data(G_CHECKSUM_SHA256,
        reinterpret_cast<const guchar*>(bytes.data()), bytes.size());
    std::string result(hex);
    g_free(hex);
    return result;
}

fs::path cache(const fs::path& workspace) {
    return fs::path(g_get_user_cache_dir()) / "monkeybyte" / "chat-media" /
           digest(workspace.string());
}

bool inside(const fs::path& root, const fs::path& path) {
    auto relative = path.lexically_relative(root);
    return !relative.empty() && *relative.begin() != "..";
}

std::string extension(std::string_view mime) {
    static constexpr std::pair<std::string_view, std::string_view> types[] = {
        {"image/svg+xml",".svg"}, {"application/pdf",".pdf"},
        {"image/png",".png"}, {"image/jpeg",".jpg"}, {"image/webp",".webp"},
        {"image/gif",".gif"}, {"audio/wav",".wav"}, {"audio/x-wav",".wav"},
        {"audio/mpeg",".mp3"}, {"audio/ogg",".ogg"}, {"audio/flac",".flac"},
        {"audio/mp4",".m4a"}, {"video/webm",".webm"}, {"video/mp4",".mp4"}};
    for (auto [type, ext] : types)
        if (mime == type) return std::string(ext);
    return {};
}

// §ChatMedia 2026-12-21. Only cache decoded tool payloads. Never put binary
// data in the transcript, a tool card or the speech stream.
std::string materialize(const fs::path& workspace, std::string data, std::string mime) {
    if (data.starts_with("data:")) {
        const auto pos = data.find(";base64,");
        if (pos == std::string::npos || pos > 80) return {};
        mime = data.substr(5, pos - 5);
        data.erase(0, pos + 8);
    }
    const auto ext = extension(mime);
    if (ext.empty() || data.empty() || data.size() > max_encoded || data.size() % 4 ||
        data.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/=")
            != std::string::npos) return {};
    gsize length = 0;
    auto* decoded = g_base64_decode(data.c_str(), &length);
    std::string bytes(reinterpret_cast<char*>(decoded), length);
    g_free(decoded);
    if (bytes.empty()) return {};

    static std::mutex cache_mutex;
    std::lock_guard lock(cache_mutex);
    const auto dir = cache(workspace);
    if (g_mkdir_with_parents(dir.c_str(), 0700) != 0) return {};
    const auto path = dir / (digest(bytes) + ext);
    std::error_code ec;
    if (fs::is_regular_file(path, ec)) return path.string();
    uintmax_t size = bytes.size();
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        if (!it->is_regular_file(ec)) continue;
        auto n = it->file_size(ec);
        if (ec || n > 128 * MiB - size) return {};
        size += n;
    }
    if (ec || !g_file_set_contents_full(path.c_str(), bytes.data(), bytes.size(),
            G_FILE_SET_CONTENTS_CONSISTENT, 0600, nullptr)) return {};
    return path.string();
}

std::string link(const File& file, std::string title) {
    if (title.empty()) title = file.path.filename().string();
    title.resize(std::min<size_t>(title.size(), 512));
    while (!title.empty() && !g_utf8_validate(title.data(), title.size(), nullptr)) title.pop_back();
    for (char& c : title)
        if (c == '[' || c == ']' || c == '\n' || c == '\r' || c == '`' || c == '\\') c = ' ';
    auto* escaped = g_uri_escape_string(file.path.c_str(), "/", true);
    auto result = "![" + title + "](" + escaped + ")";
    g_free(escaped);
    return result;
}

std::optional<File> resolve_local(const fs::path& workspace, const std::string& path,
                                  bool sandbox) {
    if (workspace.empty() || path.empty() || path.size() > 8192 ||
        path.find('\0') != std::string::npos || path.find("://") != std::string::npos) return {};
    std::error_code ec;
    // §ChatMedia 2026-12-21. Codex sandbox: links name absolute paths on
    // the shared filesystem. Only ordinary paths use project-relative lookup.
    fs::path local;
    if (sandbox) {
        if (!fs::path(path).is_absolute()) return {};
        local = fs::canonical(path, ec);
        if (ec) return {};
    } else {
        auto root = fs::canonical(workspace, ec);
        if (ec) return {};
        local = fs::canonical(root / path, ec);
        if (ec) return {};
        const auto* home = g_getenv("CODEX_HOME");
        const auto generated = (home && *home ? fs::path(home) : fs::path(g_get_home_dir()) / ".codex")
                               / "generated_images";
        // The shared workspace contains sibling projects. Check the canonical
        // target so a similar prefix or an escaping symlink cannot match.
        if (!inside(root, local) && !inside("/workspace", local) &&
            !inside(cache(root), local) && !inside(generated, local)) return {};
    }
    if (!fs::is_regular_file(local, ec)) return {};
    auto size = fs::file_size(local, ec);
    if (ec || !size || size > 512 * MiB) return {};

    std::string ext = local.extension();
    std::ranges::transform(ext, ext.begin(), [](char c) { return g_ascii_tolower(c); });
    // Check signatures too. In particular, never hand a playlist or HTML
    // document disguised as a video to the multimedia backend.
    std::array<char, 32> header{};
    std::ifstream input(local, std::ios::binary);
    input.read(header.data(), header.size());
    std::string_view h(header.data(), input.gcount());
    if (ext == ".pdf" && h.starts_with("%PDF-") && size >= 12)
        return File{local, Kind::Pdf, sandbox};
    if (ext == ".svg" && size <= 24 * MiB) {
        // Inspect only the root element, without expanding entities or loading a DTD.
        std::array<char, 16384> prefix;
        input.clear();
        input.seekg(0);
        input.read(prefix.data(), prefix.size());
        auto* reader = xmlReaderForMemory(prefix.data(), input.gcount(), nullptr, nullptr,
            XML_PARSE_NONET | XML_PARSE_NOERROR | XML_PARSE_NOWARNING);
        if (!reader) return {};
        bool svg = false;
        while (xmlTextReaderRead(reader) == 1) {
            if (xmlTextReaderNodeType(reader) != XML_READER_TYPE_ELEMENT) continue;
            svg = xmlStrEqual(xmlTextReaderConstLocalName(reader), BAD_CAST "svg");
            break;
        }
        xmlFreeTextReader(reader);
        if (svg) return File{local, Kind::Svg, sandbox};
        return {};
    }
    if (h.size() < 12) return {};
    const bool riff = h.starts_with("RIFF");
    const bool mp4 = h.substr(4,4) == "ftyp";
    const bool ebml = h.starts_with("\x1a\x45\xdf\xa3");
    if (size <= 24 * MiB &&
        ((ext == ".png" && h.starts_with("\x89PNG\r\n\x1a\n")) ||
         ((ext == ".jpg" || ext == ".jpeg") && h.starts_with("\xff\xd8\xff")) ||
         (ext == ".webp" && riff && h.substr(8,4) == "WEBP") ||
         (ext == ".gif" && (h.starts_with("GIF87a") || h.starts_with("GIF89a")))))
        return File{local, Kind::Image, sandbox};
    if ((ext == ".wav" && riff && h.substr(8,4) == "WAVE") ||
        (ext == ".flac" && h.starts_with("fLaC")) ||
        ((ext == ".ogg" || ext == ".opus" || ext == ".oga") && h.starts_with("OggS")) ||
        (ext == ".m4a" && mp4) ||
        (ext == ".mp3" && (h.starts_with("ID3") ||
          (static_cast<unsigned char>(h[0]) == 255 && (h[1] & 0xe0) == 0xe0))))
        return File{local, Kind::Audio, sandbox};
    if (((ext == ".webm" || ext == ".mkv") && ebml) ||
        ((ext == ".mp4" || ext == ".mov" || ext == ".m4v") && mp4) ||
        (ext == ".avi" && riff && h.substr(8,4) == "AVI "))
        return File{local, Kind::Video, sandbox};
    return {};
}

} // namespace

std::optional<File> resolve(const fs::path& workspace, const std::string& path) {
    return resolve_local(workspace, path, false);
}

bool valid(const fs::path& workspace, const File& file) {
    const auto current = resolve_local(workspace, file.path.string(), file.sandbox_uri);
    return current && current->path == file.path && current->kind == file.kind;
}

std::vector<Reference> references(const fs::path& workspace, const std::string& markdown, Seen& seen) {
    std::vector<Reference> refs;
    if (workspace.empty() || markdown.find("](") == std::string::npos) return refs;
    // Only recognise complete links outside literal code. Keep offsets in
    // original UTF-8 bytes for Copy Text and the existing Markdown renderer.
    std::string_view text(markdown);
    char fence = 0;
    size_t ticks = 0;
    for (size_t i = 0; i < text.size() && refs.size() < max_previews;) {
        if (i == 0 || text[i-1] == '\n') {
            auto start = text.find_first_not_of(" \t", i);
            if (start == text.npos) break;
            i = start;
            if (text.substr(i,3) == "```" || text.substr(i,3) == "~~~") {
                if (!fence) fence = text[i];
                else if (fence == text[i]) fence = 0;
                ticks = 0;
                i = text.find('\n', i);
                if (i == text.npos) break;
                ++i;
                continue;
            }
        }
        if (text[i] == '\\') { i += 2; continue; }
        if (!fence && text[i] == '`') {
            auto start = i;
            while (i < text.size() && text[i] == '`') ++i;
            if (!ticks) ticks = i-start;
            else if (ticks == i-start) ticks = 0;
            continue;
        }
        if (fence || ticks || text[i] != '[') { ++i; continue; }
        auto mid = text.find_first_of("[]\n", i+1);
        if (mid == text.npos) break;
        if (text.substr(mid,2) != "](") { i = mid; continue; }
        size_t end = mid+2;
        int depth = 1;
        for (; end < text.size() && end-mid < 8192 && text[end] != '\n'; ++end) {
            if (text[end] == '(') ++depth;
            if (text[end] == ')' && !--depth) break;
        }
        if (depth) { i = end; continue; }
        auto path = std::string(text.substr(mid+2, end-mid-2));
        if (path.starts_with('<') && path.ends_with('>')) path = path.substr(1, path.size()-2);
        const bool sandbox = path.starts_with("sandbox:/");
        if (sandbox) {
            if (path.starts_with("sandbox://") && !path.starts_with("sandbox:///")) {
                i = end+1;
                continue;
            }
            path.erase(0, path.starts_with("sandbox:///") ? 10 : 8);
            path.resize(std::min(path.size(), path.find_first_of("?#")));
        } else if (path.starts_with("file:///")) path.erase(0,7);
        if (auto* decoded = g_uri_unescape_string(path.c_str(), nullptr)) {
            path = decoded;
            g_free(decoded);
        } else if (sandbox) {
            i = end+1;
            continue;
        }
        if (auto file = resolve_local(workspace, path, sandbox)) {
            auto begin = i && text[i-1] == '!' ? i-1 : i;
            refs.push_back({begin, end+1, std::string(text.substr(i+1, mid-i-1)), *file,
                            !seen.insert(file->path.string()).second});
        }
        i = end+1;
    }
    return refs;
}

json definition() {
    json properties = {{"path", {{"type","string"}, {"description","Local media file in the project or shared /workspace tree"}}},
                       {"title", {{"type","string"}}}, {"caption", {{"type","string"}}}};
    return {{"type","function"}, {"function", {
        {"name","show_media"},
        {"description","Show a finished local image (including SVG), PDF, audio recording or video inline in Agent Chat. "
                       "Use a project-relative path or an absolute path anywhere under /workspace. No autoplay. "
                       "If historyMarkdown is returned, include it in your final answer for replay."},
        {"parameters", {{"type","object"}, {"properties",properties}, {"required",{"path"}},
                        {"additionalProperties",false}}}}}};
}

std::string presentation(const fs::path& workspace, const json& args) {
    auto file = resolve(workspace, field(args,"path"));
    if (!file) return {};
    auto title = field(args,"title");
    const auto caption = field(args,"caption");
    if (!caption.empty()) title += (title.empty() ? "" : " — ") + caption;
    return link(*file, title);
}

bool carries_media(const json& item) {
    const auto type = field(item,"type");
    if (type == "imageGeneration" || type == "imageView") return true;
    const auto* body = &item;
    const char* key = "output";
    if (type == "mcpToolCall" && item.contains("result")) {
        body = &item.at("result");
        key = "content";
    } else if (type == "dynamicToolCall") key = "contentItems";
    else if (type != "functionCallOutput") return false;
    auto parts = body->find(key);
    if (parts == body->end() || !parts->is_array()) return false;
    return std::ranges::any_of(*parts, [](const auto& part) {
        auto kind = field(part,"type");
        return kind == "image" || kind == "audio" || kind == "video" ||
               kind == "input_image" || kind == "input_audio" ||
               kind == "inputImage" || kind == "inputAudio";
    });
}

std::string completed(const fs::path& workspace, const json& item, bool show_viewed) {
    auto type = field(item,"type");
    const auto status = field(item,"status");
    if (status == "failed" || status == "cancelled" || status == "canceled" ||
        (item.contains("error") && !item.at("error").is_null()) ||
        (item.contains("failure") && !item.at("failure").is_null())) return {};
    if (type == "imageView")
        return show_viewed ? presentation(workspace,item) : "";
    if (type == "mcpToolCall" && field(item,"server") == "monkeybyte" &&
        field(item,"tool") == "show_media" && status == "completed" && item.contains("arguments"))
        return presentation(workspace,item.at("arguments"));
    if (!carries_media(item)) return {};
    std::error_code ec;
    const auto root = fs::canonical(workspace,ec);
    if (ec) return {};
    if (type == "imageGeneration") {
        auto file = resolve(root, field(item,"savedPath"));
        if (!file) file = resolve(root, materialize(root, field(item,"result"), "image/png"));
        if (file) return link(*file, "Generated image");
        return "Generated image unavailable locally.";
    }
    const auto& parts = type == "mcpToolCall" ? item.at("result").at("content") :
                  type == "dynamicToolCall" ? item.at("contentItems") : item.at("output");
    std::string output;
    size_t count = 0;
    for (const auto& part : parts) {
        std::string path;
        const auto kind = field(part,"type");
        if (kind == "image" || kind == "audio" || kind == "video")
            path = materialize(root,field(part,"data"),field(part,"mimeType"));
        else if (kind == "input_image" || kind == "input_audio" ||
                 kind == "inputImage" || kind == "inputAudio") {
            const auto url = field(part,kind == "input_image" ? "image_url" :
                                       kind == "input_audio" ? "audio_url" :
                                       kind == "inputImage" ? "imageUrl" : "audioUrl");
            path = url.starts_with("data:") ? materialize(root,url,{}) : url;
        } else continue;
        if (!output.empty()) output += '\n';
        if (auto file = resolve(root,path))
            output += link(*file, file->kind == Kind::Pdf ? "PDF" :
                                   file->kind == Kind::Svg ? "SVG" :
                                   file->kind == Kind::Image ? "Image" :
                                   file->kind == Kind::Audio ? "Audio" : "Video");
        else output += "Media preview unavailable.";
        if (++count == max_previews) break;
    }
    return output;
}
} // namespace monkeybyte::media
