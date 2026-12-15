#include "monkeybyte/ui/chat/WebFetchTool.h"

#include "monkeybyte/backend/HtmlToText.h"
#include "monkeybyte/backend/WebFetch.h"

#include <libxml/HTMLparser.h>
#include <memory>
#include <sstream>
#include <algorithm>

namespace monkeybyte {

namespace {
std::string attribute(xmlNode* node, const char* key) {
    auto* value = xmlGetProp(node, BAD_CAST key);
    if (!value)
        return {};
    std::string text(reinterpret_cast<const char*>(value));
    xmlFree(value);
    return text;
}
void render(xmlNode* node, std::string& result, std::string_view selector, bool markdown, bool& matched) {
    for (; node; node = node->next) {
        if (node->type == XML_TEXT_NODE && selector.empty() && node->content)
            result += reinterpret_cast<const char*>(node->content);
        if (node->type != XML_ELEMENT_NODE)
            continue;
        std::string tag(reinterpret_cast<const char*>(node->name));
        if (tag == "script" || tag == "style" || tag == "noscript" || tag == "head")
            continue;
        bool include = selector.empty() || tag == selector;
        if (selector.starts_with("#"))
            include = attribute(node, "id") == selector.substr(1);
        if (selector.starts_with(".")) {
            std::istringstream classes(attribute(node, "class"));
            for (std::string name; classes >> name;)
                if (name == selector.substr(1))
                    include = true;
        }
        if (!include) {
            render(node->children, result, selector, markdown, matched);
            continue;
        }
        matched = true;
        bool heading = tag.size() == 2 && tag[0] == 'h' && tag[1] >= '1' && tag[1] <= '6';
        bool block =
            heading || tag == "p" || tag == "div" || tag == "br" || tag == "li" || tag == "section";
        if (block)
            result += '\n';
        if (markdown && heading)
            result += std::string(tag[1] - '0', '#') + " ";
        if (markdown && tag == "li")
            result += "- ";
        auto link = markdown && tag == "a" ? attribute(node, "href") : "";
        if (!link.empty())
            result += "[";
        render(node->children, result, {}, markdown, matched);
        if (!link.empty())
            result += "](" + link + ")";
        if (block)
            result += '\n';
    }
}
} // namespace
nlohmann::json WebFetchTool::run(const nlohmann::json& args) {
    const std::string url = args.value("url", "");
    if (url.empty()) return {{"status", "error"}, {"error", "missing url"}};

    auto page = WebFetch::get(url);
    if (!page) return {{"status", "error"}, {"error", page.error()}};

    if (page->status < 200 || page->status >= 300)
        return {{"status", "error"},
                {"error", "HTTP " + std::to_string(page->status)},
                {"http_status", page->status},
                {"final_url", page->final_url}};
    auto selector = args.value("selector", "");
    bool markdown = args.value("format", "text") == "markdown";
    std::string text;
    if (page->content_type.contains("html") && (markdown || !selector.empty())) {
        std::unique_ptr<xmlDoc, decltype(&xmlFreeDoc)> doc(
            htmlReadMemory(page->body.data(), page->body.size(), nullptr, nullptr,
                           HTML_PARSE_NOERROR | HTML_PARSE_NOWARNING | HTML_PARSE_NONET |
                               HTML_PARSE_RECOVER),
            xmlFreeDoc);
        bool matched = false;
        if (doc)
            render(xmlDocGetRootElement(doc.get()), text, selector, markdown, matched);
        if (!matched)
            return {{"error", "No matching HTML element"}};
    } else if (!selector.empty())
        return {{"error", "Selectors require HTML"}};
    else
        text = page->content_type.contains("html") ? HtmlToText::to_text(page->body) : page->body;
    int max_chars = args.value("max_chars", 8000);
    max_chars = std::clamp(max_chars, 256, 20000);

    nlohmann::json out{{"status", "ok"},
                       {"url", url},
                       {"http_status", page->status},
                       {"final_url", page->final_url},
                       {"truncated", false},
                       {"content_type", page->content_type}};
    if (static_cast<int>(text.size()) > max_chars) {
        while (max_chars > 0 && (text[max_chars] & 0xc0) == 0x80)
            --max_chars;
        text.resize(static_cast<std::size_t>(max_chars));
        out["truncated"] = true;
    }
    out["text"] = text;
    return out;
}

} // namespace monkeybyte
