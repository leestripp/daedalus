#include "monkeybyte/ui/chat/Markdown.h"

#include <cctype>
#include <glib.h>
#include <md4c.h>
#include <algorithm>
#include <string_view>
#include <unordered_set>

namespace monkeybyte {

namespace {

std::string escape(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        switch (c) {
            case '&': out += "&amp;"; break;
            case '<': out += "&lt;"; break;
            case '>': out += "&gt;"; break;
            default: out += c;
        }
    }
    return out;
}

bool is_word_char(char c) {
    return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
}

// Process-wide active palette; initialized lazily so it can call
// Markdown::dark_palette() (main thread only — chat rendering is main-thread).
Markdown::Palette& active_palette() {
    static Markdown::Palette p = Markdown::dark_palette();
    return p;
}

} // namespace

Markdown::Palette Markdown::dark_palette() {
    // Catppuccin Mocha — matches data/theme/dark.css.
    return {"#9399b2", "#a6e3a1", "#fab387", "#cba6f7", "#1e1e2e"};
}

Markdown::Palette Markdown::light_palette() {
    // Catppuccin Latte — matches data/theme/light.css.
    return {"#60657a", "#227338", "#af4506", "#752acc", "#eff1f5"};
}

void Markdown::set_palette(const Palette& p) { active_palette() = p; }

const Markdown::Palette& Markdown::palette() { return active_palette(); }

std::string Highlighter::highlight(const std::string& code) {
    static const std::unordered_set<std::string> keywords = {
        "auto", "bool", "break", "case", "catch", "char", "class", "const",
        "continue", "def", "delete", "do", "double", "else", "enum", "false",
        "float", "for", "from", "func", "function", "if", "import", "in",
        "int", "let", "long", "new", "nullptr", "pass", "return", "short",
        "signed", "size_t", "static", "string", "struct", "switch", "template",
        "this", "throw", "true", "try", "type", "unsigned", "using", "var",
        "void", "while",
    };

    const auto& pal = Markdown::palette();
    std::string out;
    size_t i = 0;
    const size_t n = code.size();
    while (i < n) {
        const char c = code[i];
        // line comments
        if (c == '/' && i + 1 < n && code[i + 1] == '/') {
            size_t j = code.find('\n', i);
            if (j == std::string::npos) j = n;
            out += "<span foreground=\"" + pal.comment + "\">" + escape(code.substr(i, j - i)) + "</span>";
            i = j;
            continue;
        }
        if (c == '#') { // python/shell comment
            size_t j = code.find('\n', i);
            if (j == std::string::npos) j = n;
            out += "<span foreground=\"" + pal.comment + "\">" + escape(code.substr(i, j - i)) + "</span>";
            i = j;
            continue;
        }
        // strings
        if (c == '"' || c == '\'') {
            size_t j = i + 1;
            while (j < n && code[j] != c) {
                if (code[j] == '\\') ++j;
                ++j;
            }
            if (j < n) ++j;
            out += "<span foreground=\"" + pal.string + "\">" + escape(code.substr(i, j - i)) + "</span>";
            i = j;
            continue;
        }
        // numbers (incl. simple hex like 0x1F)
        if (std::isdigit(static_cast<unsigned char>(c))) {
            size_t j = i;
            while (j < n) {
                const char d = code[j];
                if (std::isdigit(static_cast<unsigned char>(d)) || d == '.') {
                    ++j;
                } else if ((d == 'x' || d == 'X') && j == i + 1 && code[i] == '0') {
                    ++j;
                } else if (j > i + 1 && code[i] == '0' &&
                           (code[i + 1] == 'x' || code[i + 1] == 'X') &&
                           std::isxdigit(static_cast<unsigned char>(d))) {
                    ++j;
                } else {
                    break;
                }
            }
            out += "<span foreground=\"" + pal.number + "\">" + escape(code.substr(i, j - i)) + "</span>";
            i = j;
            continue;
        }
        // identifiers / keywords
        if (std::isalpha(static_cast<unsigned char>(c)) || c == '_') {
            size_t j = i;
            while (j < n && is_word_char(code[j])) ++j;
            const std::string word = code.substr(i, j - i);
            if (keywords.count(word))
                out += "<span foreground=\"" + pal.keyword + "\">" + escape(word) + "</span>";
            else
                out += escape(word);
            i = j;
            continue;
        }
        out += escape(std::string(1, c));
        ++i;
    }
    return out;
}

namespace {

// §ChatMarkdown 2026-12-21. Only renderer-owned markup reaches GTK. MD4C
// balances spans even for partial messages and never interprets raw HTML.
struct ChatRenderer {
    struct List { bool ordered; unsigned next; };
    std::vector<List> lists;
    std::vector<Markdown::Block> result;
    std::string body;
    std::optional<Markdown::Code> code;
    bool item_start = false;
    unsigned quotes = 0;
    size_t cells = 0;
    std::vector<std::string> endings;

    void flush() {
        if (!body.empty()) result.push_back({std::move(body), {}});
        body.clear();
    }

    void line(bool compact = false) {
        if (!body.empty()) body += compact || !lists.empty() ? "\n" : "\n\n";
        if (quotes) body += "▎ ";
    }

    static std::string code_open() {
        return "<span font_family=\"monospace\" background=\"" + Markdown::palette().code_bg + "\">";
    }

    void begin(MD_BLOCKTYPE type, void* detail) {
        switch (type) {
        case MD_BLOCK_H: {
            line();
            const auto level = static_cast<MD_BLOCK_H_DETAIL*>(detail)->level;
            constexpr const char* sizes[] = {"155%", "135%", "118%", "110%", "105%", "100%"};
            body += std::string("<span weight=\"bold\" size=\"") + sizes[level-1] + "\">";
            break;
        }
        case MD_BLOCK_P:
            if (!item_start) line();
            item_start = false;
            break;
        case MD_BLOCK_HR:
            line();
            body += "<span alpha=\"55%\">━━━━━━━━━━━━</span>";
            break;
        case MD_BLOCK_QUOTE: ++quotes; break;
        case MD_BLOCK_UL: lists.push_back({false, 0}); break;
        case MD_BLOCK_OL:
            lists.push_back({true, static_cast<MD_BLOCK_OL_DETAIL*>(detail)->start});
            break;
        case MD_BLOCK_LI: {
            const auto& item = *static_cast<MD_BLOCK_LI_DETAIL*>(detail);
            auto& list = lists.back();
            line(true);
            body.append(std::min<size_t>(lists.size()-1, 12)*3, ' ');
            if (item.is_task) body += item.task_mark == ' ' ? "☐ " : "☑ ";
            else if (list.ordered) body += std::to_string(list.next) + ". ";
            else body += lists.size() == 1 ? "• " : "◦ ";
            ++list.next;
            item_start = true;
            break;
        }
        case MD_BLOCK_CODE: {
            flush();
            item_start = false;
            const auto& lang = static_cast<MD_BLOCK_CODE_DETAIL*>(detail)->lang;
            code.emplace();
            if (lang.size) code->language.assign(lang.text, lang.size);
            break;
        }
        case MD_BLOCK_TABLE:
            flush();
            result.emplace_back();
            break;
        case MD_BLOCK_TR: result.back().rows.emplace_back(); break;
        case MD_BLOCK_TD:
        case MD_BLOCK_TH: {
            auto align = static_cast<MD_BLOCK_TD_DETAIL*>(detail)->align;
            result.back().rows.back().push_back({{}, align == MD_ALIGN_RIGHT ? 1.f :
                                                     align == MD_ALIGN_CENTER ? .5f : 0.f});
            ++cells;
            break;
        }
        default: break;
        }
    }

    void finish_block(MD_BLOCKTYPE type) {
        switch (type) {
        case MD_BLOCK_DOC: flush(); break;
        case MD_BLOCK_H: body += "</span>"; break;
        case MD_BLOCK_UL:
        case MD_BLOCK_OL: lists.pop_back(); break;
        case MD_BLOCK_LI: item_start = false; break;
        case MD_BLOCK_QUOTE: --quotes; break;
        case MD_BLOCK_CODE: {
            // Keep the literal source separate from GTK markup. MD4C adds
            // one line ending before the closing fence.
            if (code->source.ends_with('\n')) code->source.pop_back();
            auto markup = "<span font_family=\"monospace\">" +
                          Highlighter::highlight(code->source) + "</span>";
            result.push_back({std::move(markup), {}, std::move(code)});
            code.reset();
            break;
        }
        case MD_BLOCK_TD:
        case MD_BLOCK_TH:
            result.back().rows.back().back().markup = std::move(body);
            body.clear();
            break;
        default: break;
        }
    }

    void span(MD_SPANTYPE type, void* detail) {
        std::string end;
        switch (type) {
        case MD_SPAN_STRONG: body += "<b>"; end = "</b>"; break;
        case MD_SPAN_EM: body += "<i>"; end = "</i>"; break;
        case MD_SPAN_DEL: body += "<s>"; end = "</s>"; break;
        case MD_SPAN_CODE: body += code_open(); end = "</span>"; break;
        case MD_SPAN_A:
        case MD_SPAN_IMG: {
            auto attr = type == MD_SPAN_A ? static_cast<MD_SPAN_A_DETAIL*>(detail)->href
                                          : static_cast<MD_SPAN_IMG_DETAIL*>(detail)->src;
            std::string url(attr.text ? attr.text : "", attr.size);
            if ((url.starts_with("https://") || url.starts_with("http://") ||
                 url.starts_with("mailto:")) && std::ranges::find(endings, "</a>") == endings.end()) {
                auto* escaped = g_markup_escape_text(url.data(), url.size());
                body += std::string("<a href=\"") + escaped + "\">";
                g_free(escaped);
                end = "</a>";
            } else {
                // Preserve unhandled targets without launching arbitrary URI schemes.
                body += type == MD_SPAN_IMG ? "![" : "[";
                end = "](" + escape(url) + ")";
            }
            break;
        }
        default: break;
        }
        endings.push_back(std::move(end));
    }

    void text(MD_TEXTTYPE type, const char* data, MD_SIZE length) {
        if (type == MD_TEXT_BR || type == MD_TEXT_SOFTBR) {
            body += quotes ? "\n▎ " : "\n";
        } else if (code) {
            code->source.append(data, length);
        } else {
            const std::string value(data, length);
            if (type == MD_TEXT_ENTITY && (value == "&amp;" || value == "&lt;" ||
                value == "&gt;" || value == "&quot;" || value == "&apos;")) body += value;
            else body += escape(value);
        }
    }
};

} // namespace

std::vector<Markdown::Block> Markdown::blocks(const std::string& md) {
    ChatRenderer renderer;
    MD_PARSER parser{};
    parser.flags = MD_FLAG_NOHTML | MD_FLAG_TABLES | MD_FLAG_STRIKETHROUGH |
                   MD_FLAG_TASKLISTS | MD_FLAG_PERMISSIVEURLAUTOLINKS;
    parser.enter_block = [](MD_BLOCKTYPE t, void* d, void* p) {
        auto& r = *static_cast<ChatRenderer*>(p);
        r.begin(t, d);
        return r.cells > 1024 ? 1 : 0; // Bound widget counts for generated tables.
    };
    parser.leave_block = [](MD_BLOCKTYPE t, void*, void* p) {
        static_cast<ChatRenderer*>(p)->finish_block(t);
        return 0;
    };
    parser.enter_span = [](MD_SPANTYPE t, void* d, void* p) {
        static_cast<ChatRenderer*>(p)->span(t, d);
        return 0;
    };
    parser.leave_span = [](MD_SPANTYPE, void*, void* p) {
        auto& r = *static_cast<ChatRenderer*>(p);
        r.body += r.endings.back();
        r.endings.pop_back();
        return 0;
    };
    parser.text = [](MD_TEXTTYPE t, const char* s, MD_SIZE n, void* p) {
        static_cast<ChatRenderer*>(p)->text(t, s, n);
        return 0;
    };
    auto* valid = g_utf8_make_valid(md.data(), md.size());
    std::string input(valid);
    g_free(valid);
    for (auto& c : input)
        if (static_cast<unsigned char>(c) < 32 && c != '\n' && c != '\t' && c != '\r') c = ' ';
    if (md_parse(input.data(), input.size(), &parser, &renderer) != 0)
        return {{escape(input), {}}};
    return std::move(renderer.result);
}

// During streaming use one stable label. Build table and code widgets once
// the message is complete, avoiding a grid rebuild on each token.
std::string Markdown::to_pango(const std::string& md) {
    std::string output;
    for (const auto& block : blocks(md)) {
        if (!output.empty()) output += "\n\n";
        output += block.markup;
        for (size_t i = 0; i < block.rows.size(); ++i) {
            if (i) output += '\n';
            else output += "<b>";
            const auto& row = block.rows[i];
            for (size_t j = 0; j < row.size(); ++j) {
                if (j) output += "  │  ";
                output += row[j].markup;
            }
            if (!i) output += "</b>";
        }
    }
    return output;
}

} // namespace monkeybyte
