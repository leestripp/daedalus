#include <workbench/SharedTools.h>
// SPDX-License-Identifier: BSL-1.0
// src/tools/BrainService.cpp — see BrainService.h for the action catalogue.

#include <workbench/BrainService.h>
using workbench::BrainService;

#include <workbench/SecondBrain.h>

#include <algorithm>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

BrainService::BrainService() {
    name_ = "brain";
    description_ =
        "Your Global Second Brain — a plain-markdown knowledge base "
        "GLOBAL across all projects, shared by every agent on this "
        "machine. Use it to capture, organise, find and connect "
        "long-term knowledge: research, decisions, how-tos, reference "
        "material — things worth keeping beyond this session (use "
        "'remember' for short session-scoped facts instead). Notes live "
        "in PARA folders: inbox (quick captures), projects (active "
        "goals), areas (ongoing responsibilities), resources (reference), "
        "archives (done/inactive). One idea per note; link notes with "
        "[[note-id]] wiki-links in the body. Actions: 'capture' (new "
        "note), 'search' (full-text), 'read', 'list', 'update' (replace "
        "title/tags/body), 'append' (add to body), 'file' (move to "
        "another folder), 'backlinks' (what links here), 'delete', "
        "'reindex' (rebuild the search index from disk).";
}

json BrainService::get_definition() const {
    return {
        {"type", "function"},
        {"function",
         {{"name", get_name()},
          {"description", get_description()},
          {"parameters",
           {{"type", "object"},
            {"properties",
             {{"action",
               {{"type", "string"},
                {"enum",
                 {"capture", "search", "read", "list", "update", "append", "file", "backlinks", "delete",
                  "reindex", "stats", "tags", "recent", "related", "links", "duplicates", "read_many",
                  "patch"}},
                {"description",
                 "patch: replace unique old_text with text using revision from read. related/links require "
                 "id. duplicates uses title or query. stats/tags/recent/list/search support folder, "
                 "project and tag filters. capture: new note (body required). search: full-text (query "
                 "required). read: full note (id required). list: metadata rows. update: replace given "
                 "fields (id required). append: add markdown to body (id required). file: move to folder "
                 "(id+folder required). backlinks: notes linking to id. delete: remove note (id required). "
                 "reindex: rebuild the index from the markdown files."}}},
              {"folder",
               {{"type", "string"},
                {"enum", {"inbox", "projects", "areas", "resources", "archives"}},
                {"description",
                 "PARA folder. capture: destination (default 'inbox'). list: filter. file: destination."}}},
              {"title",
               {{"type", "string"},
                {"description",
                 "Note title (capture/update). capture: falls back to the body's first heading."}}},
              {"tags",
               {{"type", "array"},
                {"items", {{"type", "string"}}},
                {"description",
                 "Tag list (capture/update). Short lowercase slugs, e.g. [\"pkm\", \"cpp\"]."}}},
              {"body",
               {{"type", "string"},
                {"description",
                 "Markdown body (capture: required; update: replace). Link notes with [[note-id]]."}}},
              {"markdown",
               {{"type", "string"}, {"description", "Markdown appended to the body (append, required)."}}},
              {"id",
               {{"type", "string"},
                {"description", "Note id (slug), as returned by capture/list/search. Required for "
                                "read/update/append/file/backlinks/delete."}}},
              {"query",
               {{"type", "string"},
                {"description", "Plain-language search text (search, required). Matches title/tags/body "
                                "with prefix + stemming."}}},
              {"tag", {{"type", "string"}, {"description", "Single tag filter (list)."}}},
              {"project",
               {{"type", "string"},
                {"description",
                 "Capture or filter by project tag. current resolves to the workspace in MonkeyByte."}}},
              {"revision",
               {{"type", "string"}, {"minLength", 1}, {"description", "Expected revision for mutations"}}},
              {"ids", {{"type", "array"}, {"items", {{"type", "string"}}}, {"maxItems", 20}}},
              {"offset", {{"type", "integer"}, {"minimum", 0}}},
              {"sort", {{"type", "string"}, {"enum", {"relevance", "updated", "title"}}}},
              {"old_text", {{"type", "string"}}},
              {"text", {{"type", "string"}}},
              {"compact", {{"type", "boolean"}}},
              {"limit",
               {{"type", "integer"},
                {"description", "Max results (search default 20, list default 100)."}}}}},
            {"required", {"action"}}}}}}};
}

json workbench::brain_definition() { return BrainService().get_definition(); }



json workbench::run_brain(const json& args) {
    const std::string action = args.value("action", "");
    try {
        auto& brain = workbench::SecondBrain::global();
        if (args.contains("revision") && args.at("revision").get<std::string>().empty())
            return {{"error", "Empty revision"}};
        if (action == "stats" || action == "tags" || action == "recent" || action == "related" ||
            action == "duplicates")
            return BrainService::do_list(brain, args);
        if (action == "links") {
            auto result = BrainService::do_read(brain, args);
            if (result.contains("links"))
                return {{"links", result["links"]}, {"status", "ok"}};
            return result;
        }
        if (action == "read_many") {
            const auto& ids = args.at("ids");
            if (!ids.is_array() || ids.empty() || ids.size() > 20)
                return {{"error", "Supply 1 to 20 ids"}};
            auto notes = json::array();
            for (auto& id : ids)
                notes.push_back(BrainService::do_read(brain, {{"id", id}}));
            return {{"status", "ok"}, {"notes", notes}};
        }
        if (action == "patch") {
            auto note = BrainService::do_read(brain, args);
            if (!note.contains("body"))
                return note;
            if (args.value("revision", "") != note.value("revision", ""))
                return {{"error", "stale_revision"}, {"code", "stale_revision"}};
            auto body = note.at("body").get<std::string>(), old = args.value("old_text", "");
            auto pos = body.find(old);
            if (old.empty() || pos == std::string::npos || body.find(old, pos + 1) != std::string::npos)
                return {{"error", "Match must occur exactly once"}};
            body.replace(pos, old.size(), args.at("text").get<std::string>());
            return BrainService::do_update(
                brain, {{"id", note["id"]}, {"revision", note["revision"]}, {"body", body}});
        }
        if (action == "capture")   return BrainService::do_capture(brain, args);
        if (action == "search")    return BrainService::do_search(brain, args);
        if (action == "read")      return BrainService::do_read(brain, args);
        if (action == "list")      return BrainService::do_list(brain, args);
        if (action == "update")    return BrainService::do_update(brain, args);
        if (action == "append")    return BrainService::do_append(brain, args);
        if (action == "file")      return BrainService::do_file(brain, args);
        if (action == "backlinks") return BrainService::do_backlinks(brain, args);
        if (action == "delete")    return BrainService::do_delete(brain, args);
        if (action == "reindex")   return BrainService::do_reindex(brain);
        return json::object({
            {"status", "error"},
            {"message", "brain: unknown or missing action '" + action +
                        "' — expected capture | search | read | list | "
                        "update | append | file | backlinks | delete | "
                        "reindex"},
        });
    } catch (const std::exception& e) {
        // FS/DB/argument errors surface as tool errors, never as crashes
        // (same containment discipline as VaultTool).
        if (std::string_view(e.what()) == "stale_revision")
            return {{"error", e.what()}, {"code", "stale_revision"}, {"status", "error"}};
        return json::object({{"status", "error"}, {"message", e.what()}});
    }
}

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

namespace {

std::string require_string(const json& args, const char* key,
                           const char* action) {
    const auto v = args.value(key, "");
    if (v.empty())
        throw std::invalid_argument(
            std::string("brain: '") + key + "' is required for action '" +
            action + "'");
    return v;
}

std::vector<std::string> string_array(const json& args, const char* key) {
    std::vector<std::string> out;
    if (!args.contains(key) || !args.at(key).is_array()) return out;
    for (const auto& item : args.at(key)) {
        if (item.is_string()) {
            const auto s = item.get<std::string>();
            if (!s.empty()) out.push_back(s);
        }
    }
    return out;
}

json note_json(const workbench::BrainNote& n) {
    return json::object({
        {"id", n.id},
        {"revision", workbench::SecondBrain::revision(n)},
        {"folder", n.folder},
        {"title", n.title},
        {"tags", n.tags},
        {"created", n.created},
        {"updated", n.updated},
        {"links", n.links},
        {"body", n.body},
    });
}

}  // anonymous namespace

json BrainService::meta_json(const workbench::SettingsStore::BrainNoteRow& m) {
    return json::object({
        {"id", m.id},
        {"folder", m.folder},
        {"title", m.title},
        {"tags", m.tags},
        {"created", m.created},
        {"updated", m.updated},
    });
}

// ---------------------------------------------------------------------------
// Action handlers
// ---------------------------------------------------------------------------

json BrainService::do_capture(workbench::SecondBrain& brain, const json& args) {
    const std::string body = require_string(args, "body", "capture");
    const std::string folder = args.value("folder", "inbox");
    auto tags = string_array(args, "tags");
    if (args.contains("project"))
        tags.push_back("project:" + args.value("project", ""));
    const auto note = brain.capture(folder, args.value("title", ""), tags, body);
    return json::object({
        {"status", "ok"},
        {"id", note.id},
        {"folder", note.folder},
        {"title", note.title},
        {"message", "captured as " + note.folder + "/" + note.id},
    });
}

static std::vector<std::string> split_tags(const std::string& csv) {
    std::istringstream in(csv);
    std::vector<std::string> tags;
    for (std::string t; std::getline(in, t, ',');) {
        t.erase(0, t.find_first_not_of(" \t"));
        if (!t.empty())
            tags.push_back(t);
    }
    return tags;
}
static json page(json rows, const json& args, bool search) {
    auto action = args.value("action", "list");
    auto tags = string_array(args, "tags");
    if (args.contains("tag"))
        tags.push_back(args.value("tag", ""));
    if (args.contains("project"))
        tags.push_back("project:" + args.value("project", ""));
    auto folder = args.value("folder", "");
    json counts = json::object(), folders = json::object();
    auto& items = rows.get_ref<json::array_t&>();
    std::erase_if(items, [&](const json& row) {
        if (!folder.empty() && row["folder"] != folder)
            return true;
        auto actual = split_tags(row.value("tags", ""));
        for (auto& tag : tags)
            if (std::ranges::find(actual, tag) == actual.end())
                return true;
        if (action == "stats" || action == "tags") {
            for (auto& t : actual)
                counts[t] = counts.value(t, 0) + 1;
            auto f = row.value("folder", "");
            folders[f] = folders.value(f, 0) + 1;
        }
        return false;
    });
    if (action == "stats" || action == "tags")
        return {{"status", "ok"}, {"count", rows.size()}, {"tags", counts}, {"folders", folders}};
    auto sort = args.value("sort", "relevance");
    if (sort == "title" || sort == "updated" || action == "recent")
        std::stable_sort(items.begin(), items.end(), [&](const json& a, const json& b) {
            return sort == "title" && action != "recent" ? a["title"] < b["title"]
                                                         : a["updated"] > b["updated"];
        });
    auto first = std::min(rows.size(), size_t(std::max(0, args.value("offset", 0))));
    auto end = std::min(rows.size(), first + std::clamp(args.value("limit", search ? 20 : 100), 1, 500));
    auto result = json::array();
    for (auto i = first; i < end; ++i) {
        auto& row = rows[i];
        if (args.value("compact", false))
            row = {{"id", row["id"]}, {"title", row["title"]}};
        result.push_back(std::move(row));
    }
    json out = {{"status", "ok"},
                {"count", result.size()},
                {"total", rows.size()},
                {"offset", first},
                {"truncated", end < rows.size()},
                {search ? "results" : "notes", std::move(result)}};
    if (!search)
        out["folders"] = workbench::SecondBrain::folders();
    return out;
}
json BrainService::do_search(workbench::SecondBrain& brain, const json& args) {
    json results = json::array();
    for (auto& h : brain.search(require_string(args, "query", "search"), 2147483647)) {
        auto row = meta_json(h.note);
        row["snippet"] = h.snippet;
        results.push_back(std::move(row));
    }
    return page(std::move(results), args, true);
}

json BrainService::do_read(workbench::SecondBrain& brain, const json& args) {
    const std::string id = require_string(args, "id", "read");
    const auto note = brain.read(id);
    if (!note.has_value())
        return json::object({
            {"status", "error"},
            {"message", "brain: no note with id '" + id + "'"},
        });
    auto j = note_json(*note);
    j["status"] = "ok";
    j["backlinks"] = brain.backlinks(id);
    return j;
}

json BrainService::do_list(workbench::SecondBrain& brain, const json& args) {
    auto action = args.value("action", "list");
    if (action == "duplicates") {
        auto query = args;
        query["query"] = args.value("title", args.value("query", ""));
        return do_search(brain, query);
    }
    json notes = json::array();
    std::optional<workbench::BrainNote> seed;
    std::vector<std::string> refs;
    if (action == "related") {
        seed = brain.read(require_string(args, "id", "related"));
        if (!seed)
            return {{"error", "Note not found"}};
        refs = brain.backlinks(seed->id);
    }
    for (auto& row : brain.list(args.value("folder", ""), "", 2147483647)) {
        if (seed) {
            if (row.id == seed->id)
                continue;
            bool linked = std::ranges::find(seed->links, row.id) != seed->links.end() ||
                          std::ranges::find(refs, row.id) != refs.end();
            for (auto& t : split_tags(row.tags))
                if (std::ranges::find(seed->tags, t) != seed->tags.end())
                    linked = true;
            if (!linked)
                continue;
        }
        notes.push_back(meta_json(row));
    }
    return page(std::move(notes), args, false);
}

json BrainService::do_update(workbench::SecondBrain& brain, const json& args) {
    const std::string id = require_string(args, "id", "update");

    std::optional<std::string> title;
    if (args.contains("title") && args.at("title").is_string())
        title = args.at("title").get<std::string>();
    std::optional<std::vector<std::string>> tags;
    if (args.contains("tags") && args.at("tags").is_array())
        tags = string_array(args, "tags");
    std::optional<std::string> body;
    if (args.contains("body") && args.at("body").is_string())
        body = args.at("body").get<std::string>();

    if (!title.has_value() && !tags.has_value() && !body.has_value())
        return json::object({
            {"status", "error"},
            {"message", "brain: update needs at least one of "
                        "title/tags/body"},
        });

    if (!brain.update(id, title, tags, body, args.value("revision", "")))
        return json::object({
            {"status", "error"},
            {"message", "brain: no note with id '" + id + "'"},
        });
    return json::object({{"status", "ok"}, {"id", id}});
}

json BrainService::do_append(workbench::SecondBrain& brain, const json& args) {
    const std::string id = require_string(args, "id", "append");
    const std::string md = require_string(args, "markdown", "append");
    if (!brain.append(id, md, args.value("revision", "")))
        return json::object({
            {"status", "error"},
            {"message", "brain: no note with id '" + id + "'"},
        });
    return json::object({{"status", "ok"}, {"id", id}});
}

json BrainService::do_file(workbench::SecondBrain& brain, const json& args) {
    const std::string id = require_string(args, "id", "file");
    const std::string folder = require_string(args, "folder", "file");
    if (!brain.move(id, folder, args.value("revision", "")))
        return json::object({
            {"status", "error"},
            {"message", "brain: no note with id '" + id + "'"},
        });
    return json::object({
        {"status", "ok"},
        {"id", id},
        {"folder", folder},
        {"message", "filed " + id + " under " + folder},
    });
}

json BrainService::do_backlinks(workbench::SecondBrain& brain, const json& args) {
    const std::string id = require_string(args, "id", "backlinks");
    const auto refs = brain.backlinks(id);
    return json::object({
        {"status", "ok"},
        {"id", id},
        {"count", refs.size()},
        {"backlinks", refs},
    });
}

json BrainService::do_delete(workbench::SecondBrain& brain, const json& args) {
    const std::string id = require_string(args, "id", "delete");
    if (!brain.remove(id, args.value("revision", "")))
        return json::object({
            {"status", "error"},
            {"message", "brain: no note with id '" + id + "'"},
        });
    return json::object({{"status", "ok"}, {"deleted", id}});
}

json BrainService::do_reindex(workbench::SecondBrain& brain) {
    const auto r = brain.reindex();
    return json::object({
        {"status", "ok"},
        {"indexed", r.indexed},
        {"removed", r.removed},
        {"message", "reindex complete: " + std::to_string(r.indexed) +
                    " (re)indexed, " + std::to_string(r.removed) +
                    " removed"},
    });
}
