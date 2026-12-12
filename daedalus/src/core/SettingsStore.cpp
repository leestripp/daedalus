// SPDX-License-Identifier: BSL-1.0
// src/core/SettingsStore.cpp
//
// SQLite-backed settings store for libdaedalus. Backed by OmniNet's
// `DB::Database` (which itself wraps sqlite3) — we do NOT directly call
// sqlite3_* APIs from daedalus. That keeps the SQLite version, error
// reporting, thread-safety policy, and prepared-statement caching in one
// place (OmniNet) instead of duplicating it here.
//
// Stored at:
//   $XDG_DATA_HOME/daedalus/daedalus.db        (default)
//       └─ ~/.local/share/daedalus/daedalus.db
//   <home>/daedalus.db                          (per-agent override)
//
// Schema is created idempotently on first open. `schema_version` table
// keeps migrations straightforward.
//
// §B1 fix: every public method that takes a string argument now uses a
// prepared statement with `?` placeholders + `Statement::bind(...)`. No
// user-controlled value is ever concatenated into a SQL string.
//
// §B2 fix (v0.5.1): SettingsStore is no longer pimpl'd. The Impl fields
// (path_ + db_) are inlined into the class, making it copyable/movable.
// for_home() returns by value; the DbPool entry outlives all copies.

#include "daedalus/settings.h"

#include <cassert>
#include <chrono>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>

#include <nlohmann/json.hpp>
#include <db/Database.h>      // OmniNet::DB::Database — sqlite3 wrapper
#include <sqlite3.h>          // sqlite3_errcode / sqlite3_errmsg for step checks

#include "daedalus/paths.h"   // Paths::global() for the default DB path
#include "daedalus/ProviderPlugin.h"
#include "daedalus/ProviderRegistry.h"
#include "core/Logger.h"

namespace fs = std::filesystem;

namespace {

// Per-DB-path mutex pool. SettingsStore copies for the same DB path share the
// same mutex so that prepared-statement access is serialised across all
// handles that point at the same SQLite file.
std::shared_ptr<std::recursive_mutex> mutex_for_path(const fs::path& p)
{
    static std::mutex mu;
    static std::unordered_map<std::string, std::weak_ptr<std::recursive_mutex>> map;

    std::lock_guard<std::mutex> lk(mu);
    const std::string key = p.lexically_normal().string();
    auto it = map.find(key);
    if (it != map.end()) {
        if (auto sp = it->second.lock()) {
            return sp;
        }
    }
    auto sp = std::make_shared<std::recursive_mutex>();
    map[key] = sp;
    return sp;
}

// Throw if the last SQLite result on this handle is an actual error (not
// SQLITE_DONE or SQLITE_OK). OmniNet's Statement::step() returns false for
// both "no more rows" and any error, so callers must check the handle error
// state explicitly to avoid silently ignoring failed writes.
void throw_on_step_error(OmniNet::DB::Database* db, int allowed = SQLITE_DONE)
{
    if (!db || !db->handle()) return;
    const int rc = sqlite3_errcode(db->handle());
    if (rc != SQLITE_OK && rc != allowed) {
        const char* msg = sqlite3_errmsg(db->handle());
        throw OmniNet::DB::DatabaseException(
            std::string("SQLite step failed: ") + (msg ? msg : "unknown"), rc);
    }
}

}  // anonymous namespace

namespace daedalus {

// ============================================================================
// Built-in max_context_size defaults for known models
// ============================================================================
namespace {
int builtin_max_context_size(std::string_view model_name)
{
    // Map is keyed by the settings name (e.g. "minimax-m2.7") so the user
    // can also match by the model id (e.g. "MiniMax-M2.7") if needed.
    // Entries are (setting_name, context_size) pairs.
    static const std::pair<std::string_view, int> known_models[] = {
        // MiniMax models
        {"minimax-m3",      500000},  // 500K tokens (actual model limit)
        {"MiniMax-M3",     500000},
        {"minimax-m2.7",    200000},  // 200K tokens
        {"MiniMax-M2.7",   200000},
        {"minimax",         500000},  // Default MiniMax alias
        {"minimax-m2",      200000},  // Default MiniMax-M2 alias
        // OpenAI models
        {"gpt-4",           8192},
        {"gpt-4-32k",       32768},
        {"gpt-4-turbo",     128000},
        {"gpt-4o",          128000},
        {"gpt-4o-mini",     128000},
        {"gpt-3.5-turbo",    16385},
        {"o1",              200000},
        {"o1-mini",         128000},
        {"o3-mini",         200000},
        // Anthropic models
        {"claude-3-opus",       200000},
        {"claude-3-sonnet",     200000},
        {"claude-3-haiku",      200000},
        {"claude-3.5-sonnet",   200000},
        {"claude-3.5-haiku",    200000},
        // DeepSeek models
        {"deepseek-chat",       128000},
        {"deepseek-coder",      128000},
    };

    for (const auto& [name, size] : known_models) {
        if (name == model_name) return size;
    }
    return 0;  // 0 means "unknown" — caller applies the 1M fallback
}

// §ProviderPlugins: resolve the plugin for a provider row. The explicit
// `plugin` hint wins; otherwise auto-detect from name/host (resolve()
// always falls back to the OpenAI-compatible default, so this never
// returns nullptr).
std::shared_ptr<ProviderPlugin> plugin_for_row(std::string_view hint,
                                               std::string_view name,
                                               std::string_view host)
{
    if (!hint.empty()) {
        if (auto pl = ProviderRegistry::plugin_for_name(hint)) {
            // Compatibility for providers saved before Strata existed: their
            // explicit generic hint must not hide the now-specific plugin.
            // Other generic pins (notably Ollama/loopback) remain authoritative.
            if (hint != "openai-compatible" ||
                ProviderRegistry::resolve(name, host)->name() != "strata")
                return pl;
        }
    }
    return ProviderRegistry::resolve(name, host);
}
}  // anonymous namespace

// ============================================================================
// Schema
// ============================================================================
namespace {

constexpr int kSchemaVersion = 11;

/// §SECOND-BRAIN (schema v10): brain_notes metadata + brain_fts FTS5
/// index. The markdown files are the source of truth; these tables
/// are a rebuildable cache. FTS5 is compiled into every mainstream
/// SQLite (verified: system libsqlite3 on this project), and OmniNet
/// links the system SQLite3 — no amalgamation risk.

/// §WEB-SEARCH-CORE (schema v8): the 8 built-in web_search providers and
/// their default priorities (lower = tried earlier in the failover chain).
/// Only duckduckgo is enabled by default (key-less, zero config).
/// §WEB-SEARCH-HYBRID (schema v9): migrate_to_v9 replaces the duckduckgo
/// row with "hybrid" (Bing→DuckDuckGo key-less HTML chain) — the seed
/// list keeps duckduckgo for historical v8 DBs; v9 always converts.
constexpr const char* kWebSearchProviderSeeds[][2] = {
    {"brave",      "10"},
    {"tavily",     "20"},
    {"exa",        "30"},
    {"firecrawl",  "40"},
    {"serper",     "50"},
    {"serpapi",    "60"},
    {"searxng",    "70"},
    {"duckduckgo", "80"},
};

constexpr const char* kSchemaSql = R"sql(
CREATE TABLE IF NOT EXISTS schema_version (
    version INTEGER PRIMARY KEY
);

CREATE TABLE IF NOT EXISTS providers (
    name               TEXT PRIMARY KEY,
    host               TEXT NOT NULL,
    api_key            TEXT NOT NULL,
    chat_endpoint      TEXT NOT NULL DEFAULT '/v1/chat/completions',
    discovery_endpoint TEXT NOT NULL DEFAULT '/v1/models',
    timeout_seconds    INTEGER NOT NULL DEFAULT 30,
    -- §ProviderPlugins: registered provider-plugin name; '' = auto-detect
    -- from provider name/host at runtime.
    plugin             TEXT NOT NULL DEFAULT ''
);

CREATE TABLE IF NOT EXISTS models (
    name             TEXT PRIMARY KEY,
    provider         TEXT NOT NULL REFERENCES providers(name),
    model_id         TEXT NOT NULL,
    max_context_size INTEGER NOT NULL DEFAULT 0,
    temperature      REAL    NOT NULL DEFAULT 0.0
);

CREATE TABLE IF NOT EXISTS kv_settings (
    key   TEXT PRIMARY KEY,
    value TEXT NOT NULL
);

-- §v0.5.0: schema v2 adds description, bearer_token, enabled for full
-- parity with McpServerConfig. Pre-v2 DBs get an in-place ALTER TABLE
-- migration below.
CREATE TABLE IF NOT EXISTS mcp_servers (
    name        TEXT PRIMARY KEY,
    transport   TEXT NOT NULL DEFAULT 'stdio',
    command     TEXT,
    args_json   TEXT,
    env_json    TEXT,
    url         TEXT,
    bearer_token TEXT,
    description TEXT,
    enabled     INTEGER NOT NULL DEFAULT 1
);

CREATE TABLE IF NOT EXISTS serper_config (
    id      INTEGER PRIMARY KEY CHECK (id = 1),  -- singleton row
    api_key TEXT NOT NULL
);

-- §SEARXNG-CORE (schema v7): self-hosted SearXNG metasearch instance.
-- Auth is HTTP Basic; empty username = no Authorization header sent.
CREATE TABLE IF NOT EXISTS searxng_config (
    id       INTEGER PRIMARY KEY CHECK (id = 1),  -- singleton row
    base_url TEXT NOT NULL,
    username TEXT NOT NULL DEFAULT '',
    password TEXT NOT NULL DEFAULT '',
    enabled  INTEGER NOT NULL DEFAULT 1
);

-- §WEB-SEARCH-CORE (schema v8): unified web_search provider registry.
-- One row per provider; enabled rows form the failover chain ordered by
-- priority (lower first). api_key/base_url/username/password use is
-- provider-dependent (see WebSearchProviderSettings in settings.h).
CREATE TABLE IF NOT EXISTS web_search_providers (
    name     TEXT PRIMARY KEY,
    enabled  INTEGER NOT NULL DEFAULT 0,
    api_key  TEXT NOT NULL DEFAULT '',
    base_url TEXT NOT NULL DEFAULT '',
    username TEXT NOT NULL DEFAULT '',
    password TEXT NOT NULL DEFAULT '',
    priority INTEGER NOT NULL DEFAULT 0
);

-- §TASK-2026-09-21-01 (schema v6): encrypted secrets vault. Metadata is
-- plaintext so list() works without decryption; the secret payload is a
-- base64'd AES-256-GCM blob (nonce ‖ ciphertext ‖ tag), AAD = name.
CREATE TABLE IF NOT EXISTS vault_entries (
    name        TEXT PRIMARY KEY,
    kind        TEXT NOT NULL DEFAULT 'custom',
    description TEXT NOT NULL DEFAULT '',
    nonce_b64   TEXT NOT NULL,
    payload_b64 TEXT NOT NULL,
    created_at  TEXT NOT NULL,
    updated_at  TEXT NOT NULL
);

-- §SECOND-BRAIN (schema v10): Second Brain index. Source of truth is the
-- markdown tree (second_brain_directory/<folder>/<id>.md, default
-- <user_data_root>/brain); these tables
-- are a rebuildable cache. brain_notes holds metadata for list/reindex
-- diffs (mtime+size); brain_fts is the FTS5 full-text index over
-- title/tags/body. porter unicode61 tokenizer: stemming + Unicode folding.
CREATE TABLE IF NOT EXISTS brain_notes (
    id      TEXT PRIMARY KEY,
    folder  TEXT NOT NULL DEFAULT 'inbox',
    title   TEXT NOT NULL DEFAULT '',
    tags    TEXT NOT NULL DEFAULT '',
    created TEXT NOT NULL DEFAULT '',
    updated TEXT NOT NULL DEFAULT '',
    mtime   INTEGER NOT NULL DEFAULT 0,
    size    INTEGER NOT NULL DEFAULT 0
);

CREATE VIRTUAL TABLE IF NOT EXISTS brain_fts USING fts5(
    id UNINDEXED,
    title,
    tags,
    body,
    tokenize = 'porter unicode61'
);
)sql";

/// Per-version migrations. Called when schema_version table reports
/// a value less than kSchemaVersion. Each entry bumps v → v+1.
void migrate_to_v2(OmniNet::DB::Database& db)
{
    // v2: add mcp_servers.description / bearer_token / enabled.
    // ALTER TABLE columns; idempotent (catch "duplicate column" errors).
    // Column names are constants — no user input flows here, raw execute()
    // is safe.
    auto add_col = [&](const std::string& col, const std::string& def) {
        try {
            db.execute("ALTER TABLE mcp_servers ADD COLUMN " + col + " " + def);
        } catch (...) {
            // Column already exists — fine.
        }
    };
    add_col("bearer_token", "TEXT");
    add_col("description",  "TEXT");
    add_col("enabled",      "INTEGER NOT NULL DEFAULT 1");
}

void migrate_to_v3(OmniNet::DB::Database& db)
{
    // v3: add models.provider for grouping models by provider label.
    try {
        db.execute("ALTER TABLE models ADD COLUMN provider TEXT NOT NULL DEFAULT ''");
    } catch (...) {
        // Column already exists — fine.
    }
}

void migrate_to_v4(OmniNet::DB::Database& db)
{
    // v4: split provider-level settings into a separate providers table.
    // Models keep only model-specific settings and reference providers by name.
    db.execute(
        "CREATE TABLE IF NOT EXISTS providers ("
        "name TEXT PRIMARY KEY, "
        "host TEXT NOT NULL, "
        "api_key TEXT NOT NULL, "
        "chat_endpoint TEXT NOT NULL DEFAULT '/v1/chat/completions', "
        "discovery_endpoint TEXT NOT NULL DEFAULT '/v1/models', "
        "timeout_seconds INTEGER NOT NULL DEFAULT 30)");

    // Migrate existing models that still have provider-level columns.
    // We detect the old schema by checking whether the 'host' column exists.
    bool has_old_columns = false;
    try {
        db.query("PRAGMA table_info(models)", [&](const std::vector<std::string>& row) {
            if (row.size() >= 2 && row[1] == "host") {
                has_old_columns = true;
                return false; // stop iterating
            }
            return true;
        });
    } catch (...) {
    }

    if (has_old_columns) {
        // Create a provider for each distinct provider label.
        db.query(
            "SELECT DISTINCT provider, host, api_key, chat_endpoint "
            "FROM models WHERE host <> '' AND provider <> ''",
            [&](const std::vector<std::string>& row) {
                if (row.size() < 4) return true;
                std::string provider_name = row[0].empty() ? "legacy" : row[0];
                std::string host = row[1];
                std::string api_key = row[2];
                std::string chat_endpoint = row[3].empty() ? "/v1/chat/completions" : row[3];

                auto stmt = db.prepare(
                    "INSERT OR IGNORE INTO providers(name, host, api_key, chat_endpoint) "
                    "VALUES(?, ?, ?, ?)");
                stmt.bind(1, provider_name);
                stmt.bind(2, host);
                stmt.bind(3, api_key);
                stmt.bind(4, chat_endpoint);
                stmt.step();
                return true;
            });

        // For models whose provider label has no row, synthesize one per model.
        db.query(
            "SELECT name, host, api_key, chat_endpoint FROM models "
            "WHERE provider = '' OR provider NOT IN (SELECT name FROM providers)",
            [&](const std::vector<std::string>& row) {
                if (row.size() < 4) return true;
                std::string provider_name = "legacy-" + row[0];
                std::string host = row[1];
                std::string api_key = row[2];
                std::string chat_endpoint = row[3].empty() ? "/v1/chat/completions" : row[3];

                {
                    auto stmt = db.prepare(
                        "INSERT OR IGNORE INTO providers(name, host, api_key, chat_endpoint) "
                        "VALUES(?, ?, ?, ?)");
                    stmt.bind(1, provider_name);
                    stmt.bind(2, host);
                    stmt.bind(3, api_key);
                    stmt.bind(4, chat_endpoint);
                    stmt.step();
                }

                {
                    auto stmt = db.prepare("UPDATE models SET provider = ? WHERE name = ?");
                    stmt.bind(1, provider_name);
                    stmt.bind(2, row[0]);
                    stmt.step();
                }
                return true;
            });

        // Re-create models table without provider-level columns.
        db.execute(
            "CREATE TABLE models_new ("
            "name TEXT PRIMARY KEY, "
            "provider TEXT NOT NULL REFERENCES providers(name), "
            "model_id TEXT NOT NULL, "
            "max_context_size INTEGER NOT NULL DEFAULT 0, "
            "temperature REAL NOT NULL DEFAULT 0.0)");

        db.execute(
            "INSERT INTO models_new(name, provider, model_id, max_context_size, temperature) "
            "SELECT m.name, "
            "COALESCE((SELECT p.name FROM providers p "
            "          WHERE p.name = m.provider AND m.provider <> ''), "
            "         'legacy-' || m.name), "
            "m.model_id, m.max_context_size, m.temperature "
            "FROM models m");

        db.execute("DROP TABLE models");
        db.execute("ALTER TABLE models_new RENAME TO models");
    }
}

void migrate_to_v5(OmniNet::DB::Database& db)
{
    // v5 (§ProviderPlugins): providers.plugin — registered provider-plugin
    // name. '' = auto-detect from provider name/host at runtime, so
    // existing rows automatically pick up built-in plugins as they ship.
    try {
        db.execute("ALTER TABLE providers ADD COLUMN plugin TEXT NOT NULL DEFAULT ''");
    } catch (...) {
        // Column already exists — fine.
    }
}

void migrate_to_v6(OmniNet::DB::Database& db)
{
    // v6 (§TASK-2026-09-21-01): vault_entries table. CREATE IF NOT EXISTS
    // — idempotent for DBs that already ran the updated kSchemaSql.
    db.execute(
        "CREATE TABLE IF NOT EXISTS vault_entries ("
        "name TEXT PRIMARY KEY, "
        "kind TEXT NOT NULL DEFAULT 'custom', "
        "description TEXT NOT NULL DEFAULT '', "
        "nonce_b64 TEXT NOT NULL, "
        "payload_b64 TEXT NOT NULL, "
        "created_at TEXT NOT NULL, "
        "updated_at TEXT NOT NULL)");
}

void migrate_to_v7(OmniNet::DB::Database& db)
{
    // v7: add searxng_config (self-hosted SearXNG metasearch instance).
    // Idempotent — kSchemaSql also creates it on fresh DBs.
    db.execute(
        "CREATE TABLE IF NOT EXISTS searxng_config ("
        " id INTEGER PRIMARY KEY CHECK (id = 1),"
        " base_url TEXT NOT NULL,"
        " username TEXT NOT NULL DEFAULT '',"
        " password TEXT NOT NULL DEFAULT '',"
        " enabled INTEGER NOT NULL DEFAULT 1)");
}

void migrate_to_v8(OmniNet::DB::Database& db)
{
    // v8 (§WEB-SEARCH-CORE): web_search_providers table replaces the
    // serper_search/searxng_search singleton config tables. Seed the 8
    // built-in providers (duckduckgo enabled, rest disabled), then copy
    // any existing serper_config / searxng_config values across so
    // working setups keep working. Old tables are LEFT IN PLACE
    // (read-only legacy) — no data loss, downgrade-safe.
    db.execute(
        "CREATE TABLE IF NOT EXISTS web_search_providers ("
        " name TEXT PRIMARY KEY,"
        " enabled INTEGER NOT NULL DEFAULT 0,"
        " api_key TEXT NOT NULL DEFAULT '',"
        " base_url TEXT NOT NULL DEFAULT '',"
        " username TEXT NOT NULL DEFAULT '',"
        " password TEXT NOT NULL DEFAULT '',"
        " priority INTEGER NOT NULL DEFAULT 0)");

    auto seed = [&](const char* name, const char* priority,
                    int enabled, const std::string& api_key,
                    const std::string& base_url,
                    const std::string& username,
                    const std::string& password) {
        // All values come from legacy DB reads or literals; parameterised
        // via INSERT OR IGNORE so re-seeding never clobbers user edits.
        try {
            auto stmt = db.prepare(
                "INSERT OR IGNORE INTO web_search_providers"
                "(name, enabled, api_key, base_url, username, password,"
                " priority) VALUES (?, ?, ?, ?, ?, ?, ?)");
            stmt.bind(1, std::string(name));
            stmt.bind(2, enabled);
            stmt.bind(3, api_key);
            stmt.bind(4, base_url);
            stmt.bind(5, username);
            stmt.bind(6, password);
            stmt.bind(7, std::stoi(priority));
            (void)stmt.step();
        } catch (...) {
            // Seeding is best-effort; a bad row must not abort migration.
        }
    };

    // Legacy values to carry over.
    std::string serper_key;
    std::string sx_url, sx_user, sx_pass;
    int sx_enabled = 1;
    try {
        auto row = db.queryOne(
            "SELECT api_key FROM serper_config WHERE id = 1");
        if (row.has_value() && !row->empty()) serper_key = (*row)[0];
    } catch (...) { /* table absent on some v8-upgraded DBs — fine */ }
    try {
        auto row = db.queryOne(
            "SELECT base_url, username, password, enabled"
            " FROM searxng_config WHERE id = 1");
        if (row.has_value() && row->size() >= 4) {
            sx_url     = (*row)[0];
            sx_user    = (*row)[1];
            sx_pass    = (*row)[2];
            sx_enabled = ((*row)[3] != "0") ? 1 : 0;
        }
    } catch (...) { /* ditto */ }

    for (const auto& [name, prio] : kWebSearchProviderSeeds) {
        const std::string id = name;
        if (id == "serper")
            seed(name, prio, serper_key.empty() ? 0 : 1, serper_key, "", "", "");
        else if (id == "searxng")
            seed(name, prio, (sx_url.empty() ? 0 : sx_enabled), "", sx_url,
                 sx_user, sx_pass);
        else if (id == "duckduckgo")
            seed(name, prio, 1, "", "", "", "");
        else
            seed(name, prio, 0, "", "", "", "");
    }
}

void migrate_to_v9(OmniNet::DB::Database& db)
{
    // v9 (§WEB-SEARCH-HYBRID): DuckDuckGo's HTML endpoint 202-blocks most
    // datacenter traffic, so the key-less fallback provider is now
    // "hybrid" (Bing → DuckDuckGo HTML, first non-empty wins). Replace
    // the duckduckgo row, preserving the user's enabled/priority choice.
    int enabled = 1;
    int priority = 80;
    try {
        auto row = db.queryOne(
            "SELECT enabled, priority FROM web_search_providers"
            " WHERE name = 'duckduckgo'");
        if (row.has_value() && row->size() >= 2) {
            enabled = ((*row)[0] != "0") ? 1 : 0;
            priority = std::stoi((*row)[1]);
        }
    } catch (...) { /* table absent (pre-v8 DB) — defaults are fine */ }

    try {
        db.execute(
            "DELETE FROM web_search_providers WHERE name = 'duckduckgo'");
        auto stmt = db.prepare(
            "INSERT OR IGNORE INTO web_search_providers"
            "(name, enabled, priority) VALUES ('hybrid', ?, ?)");
        stmt.bind(1, enabled);
        stmt.bind(2, priority);
        (void)stmt.step();
    } catch (...) { /* best-effort, same discipline as v8 seeding */ }
}

void migrate_to_v10(OmniNet::DB::Database& db)
{
    // v10 (§SECOND-BRAIN): brain_notes + brain_fts. CREATE IF NOT EXISTS
    // is idempotent; the tables start empty and SecondBrain::reindex()
    // fills them from the markdown tree on first use.
    db.execute(
        "CREATE TABLE IF NOT EXISTS brain_notes ("
        "id TEXT PRIMARY KEY, "
        "folder TEXT NOT NULL DEFAULT 'inbox', "
        "title TEXT NOT NULL DEFAULT '', "
        "tags TEXT NOT NULL DEFAULT '', "
        "created TEXT NOT NULL DEFAULT '', "
        "updated TEXT NOT NULL DEFAULT '', "
        "mtime INTEGER NOT NULL DEFAULT 0, "
        "size INTEGER NOT NULL DEFAULT 0)");
    db.execute(
        "CREATE VIRTUAL TABLE IF NOT EXISTS brain_fts USING fts5("
        "id UNINDEXED, title, tags, body, "
        "tokenize = 'porter unicode61')");
}

void migrate_to_v11(OmniNet::DB::Database& db)
{
    // §CHATGPT-REMOVAL (2026-12-12): the ChatGPT-plan OAuth provider was
    // removed. Delete only its explicitly tagged providers and dependent
    // models/selections. Ordinary OpenAI API-key providers are untouched.
    const std::string chatgpt_providers =
        "(SELECT name FROM providers WHERE plugin = 'openai-chatgpt')";
    const std::string chatgpt_models =
        "(SELECT name FROM models WHERE provider IN " + chatgpt_providers + ")";
    db.execute("DELETE FROM kv_settings WHERE key IN "
        "('default_model_name', 'selected-model', 'read_image_model_name') "
        "AND value IN " + chatgpt_models);
    db.execute("DELETE FROM kv_settings WHERE key = 'read_image_provider' "
        "AND value IN " + chatgpt_providers);
    db.execute("DELETE FROM models WHERE provider IN " + chatgpt_providers);
    db.execute("DELETE FROM providers WHERE plugin = 'openai-chatgpt'");
}

void ensure_schema(OmniNet::DB::Database& db)
{
    db.execute(kSchemaSql);

    // schema_version row. The constants here are integer literals — no
    // user input. Raw execute() is safe.
    int current_version = 0;
    auto row = db.queryOne("SELECT version FROM schema_version LIMIT 1");
    if (row.has_value() && !row->empty()) {
        try {
            current_version = std::stoi((*row)[0]);
        } catch (...) {
            current_version = 0;
        }
    } else {
        db.execute("INSERT OR IGNORE INTO schema_version(version) VALUES (" +
                   std::to_string(kSchemaVersion) + ")");
        current_version = kSchemaVersion;
    }

    // Run any pending per-version migrations.
    if (current_version < 2) migrate_to_v2(db);
    if (current_version < 3) migrate_to_v3(db);
    if (current_version < 4) migrate_to_v4(db);
    if (current_version < 5) migrate_to_v5(db);
    if (current_version < 6) migrate_to_v6(db);
    if (current_version < 7) migrate_to_v7(db);
    if (current_version < 8) migrate_to_v8(db);
    if (current_version < 9) migrate_to_v9(db);
    if (current_version < 10) migrate_to_v10(db);
    if (current_version < 11) migrate_to_v11(db);

    // §WEB-SEARCH-CORE: seed the provider registry whenever it is empty —
    // covers fresh DBs (schema_version is written as v8 immediately, so
    // migrate_to_v8 never fires) and DBs whose table was wiped.
    // INSERT OR IGNORE inside migrate_to_v8 keeps this idempotent.
    try {
        auto cnt = db.queryOne("SELECT COUNT(*) FROM web_search_providers");
        if (!cnt.has_value() || cnt->empty() || (*cnt)[0] == "0") {
            migrate_to_v8(db);
            migrate_to_v9(db);
        }
    } catch (...) {
        // Table missing (shouldn't happen — kSchemaSql creates it): seed.
        migrate_to_v8(db);
        migrate_to_v9(db);
    }

    // Update the stored version if it advanced.
    if (current_version != kSchemaVersion) {
        // SQLite's UPSERT pattern. Set to current version.
        db.execute("DELETE FROM schema_version");
        db.execute("INSERT OR IGNORE INTO schema_version(version) VALUES (" +
                   std::to_string(kSchemaVersion) + ")");
    }
}

ProviderConfig row_to_provider(const std::vector<std::string>& r)
{
    // SELECT order: name, host, api_key, chat_endpoint, discovery_endpoint,
    // timeout_seconds, plugin
    ProviderConfig p;
    if (r.size() < 6) return p;
    p.name               = r[0];
    p.host               = r[1];
    p.api_key            = r[2];
    p.chat_endpoint      = r[3];
    p.discovery_endpoint = r[4];
    try {
        p.timeout_seconds = std::stoi(r[5]);
    } catch (...) {
        p.timeout_seconds = 30;
    }
    if (r.size() >= 7) p.plugin = r[6];  // §ProviderPlugins
    return p;
}

ModelConfig row_to_model(const std::vector<std::string>& r)
{
    // SELECT order: name, provider, model_id, max_context_size, temperature
    ModelConfig m;
    if (r.size() < 5) return m;
    m.name             = r[0];
    m.provider         = r[1];
    m.model_id         = r[2];
    try {
        m.max_context_size = std::stoi(r[3]);
        m.temperature      = std::stod(r[4]);
    } catch (...) {
        m.max_context_size = 0;
        m.temperature      = 0.0;
    }
    return m;
}

}  // anonymous namespace

// ============================================================================
// Prepared-statement helpers (§B1 fix)
// ============================================================================
//
// Every public method on SettingsStore that takes a string parameter
// routes through these helpers instead of concatenating into a SQL
// string. Bind accepts int, int, double, std::string, std::string_view
// — overloads on the argument type do the right thing.
//
// The fold expression `(stmt.bind(idx++, arg), ...)` expands left-to-right
// so idx increments cleanly across positions 1..N.
namespace {

template <typename... Args>
void bind_args(OmniNet::DB::Database::Statement& stmt, Args&&... args)
{
    int idx = 1;
    (stmt.bind(idx++, std::forward<Args>(args)), ...);
}

/// Execute a prepared statement (no result rows). Used for INSERT /
/// UPDATE / DELETE. Locks the per-path mutex and verifies that step()
/// finished with SQLITE_DONE rather than an error code.
template <typename... Args>
void exec_prepared(std::recursive_mutex& mu,
                   OmniNet::DB::Database& db,
                   const std::string& sql,
                   Args&&... args)
{
    std::lock_guard<std::recursive_mutex> lk(mu);
    auto stmt = db.prepare(sql);
    bind_args(stmt, std::forward<Args>(args)...);
    stmt.step();  // INSERT/UPDATE/DELETE — discard the "no row" return.
    throw_on_step_error(&db, SQLITE_DONE);
}

/// Query first row via a prepared statement.
template <typename... Args>
std::optional<std::vector<std::string>>
query_one_prepared(std::recursive_mutex& mu,
                   OmniNet::DB::Database& db,
                   const std::string& sql,
                   Args&&... args)
{
    std::lock_guard<std::recursive_mutex> lk(mu);
    auto stmt = db.prepare(sql);
    bind_args(stmt, std::forward<Args>(args)...);
    if (!stmt.step()) {
        throw_on_step_error(&db, SQLITE_DONE);
        return std::nullopt;
    }
    std::vector<std::string> row;
    for (int i = 0; i < stmt.columnCount(); ++i) {
        row.push_back(stmt.columnText(i));
    }
    return row;
}

/// Query all rows via a prepared statement.
std::vector<std::vector<std::string>>
query_all_prepared(std::recursive_mutex& mu,
                   OmniNet::DB::Database& db, const std::string& sql)
{
    std::lock_guard<std::recursive_mutex> lk(mu);
    std::vector<std::vector<std::string>> rows;
    auto stmt = db.prepare(sql);
    while (stmt.step()) {
        std::vector<std::string> row;
        for (int i = 0; i < stmt.columnCount(); ++i) {
            row.push_back(stmt.columnText(i));
        }
        rows.push_back(std::move(row));
    }
    throw_on_step_error(&db, SQLITE_DONE);
    return rows;
}

}  // anonymous namespace (prepared-statement helpers)

// ============================================================================
// Per-path singleton DB pool. One sqlite3 handle per unique db_path so
// a SettingsStore copy (or two for_home(home) calls) shares the same
// connection. Opens lazily on first use.
// ============================================================================
class DbPool
{
public:
    static DbPool& instance()
    {
        static DbPool p;
        return p;
    }

    OmniNet::DB::Database& get(const fs::path& path)
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = dbs_.find(path);
        // If the cached handle's file was removed out from under us,
        // drop the stale handle and reopen. (Real users stop daedalus
        // before nuking the DB — but tests delete the file constantly.)
        if (it != dbs_.end() && !fs::exists(path)) {
            dbs_.erase(it);
            it = dbs_.end();
        }
        if (it == dbs_.end()) {
            // Open + migrate + store.
            fs::create_directories(path.parent_path());
            auto db = std::make_unique<OmniNet::DB::Database>();
            db->open(path.string());
            db->setBusyTimeout(std::chrono::milliseconds(5000));
            db->enableWAL(true);
            const auto journal_mode = db->queryOne("PRAGMA journal_mode");
            if (!journal_mode.has_value() || journal_mode->empty() ||
                (*journal_mode)[0] != "wal") {
                throw std::runtime_error(
                    "SettingsStore: SQLite WAL mode is required for "
                    "multi-process access");
            }
            // Schema inspection and migration must share one write lock.
            // A deferred BEGIN lets two fresh processes both observe the
            // missing singleton version row and race to insert it.
            db->execute("BEGIN IMMEDIATE");
            try {
                ensure_schema(*db);
                db->execute("COMMIT");
            } catch (...) {
                db->execute("ROLLBACK");
                throw;
            }
            it = dbs_.emplace(path, std::move(db)).first;
        }
        return *it->second;
    }

private:
    std::mutex mu_;
    std::unordered_map<fs::path, std::unique_ptr<OmniNet::DB::Database>> dbs_;
};

// ============================================================================
// SettingsStore ctor
// ============================================================================

// §B2 fix (v0.5.1): Impl fields (path_ + db_) are now inlined into the
// class. This constructor directly initialises those members instead of
// allocating a separate Impl struct.
//
// Note: the second constructor argument is kept for source compatibility
// but has no effect — auto-migration was removed in v0.5.2.
SettingsStore::SettingsStore(fs::path db_path, bool /*auto_migrate*/) {
    path_  = std::move(db_path);
    mutex_ = mutex_for_path(path_);
    db_    = &DbPool::instance().get(path_);
}
// ============================================================================
// instance() / for_home()
// ============================================================================
fs::path default_db_path()
{
    // XDG_DATA_HOME/daedalus/daedalus.db (default
    // ~/.local/share/daedalus/daedalus.db) — matches the plan.
    fs::path dir = fs::path(Paths::global().user_data_root());
    fs::create_directories(dir);
    return dir / "daedalus.db";
}

SettingsStore& SettingsStore::instance()
{
    // v0.5.0: no auto-migration — the DB is the source of truth.
    // Populate it via the CLI or API before first use. (The migration
    // was a one-time event; there is no ongoing JSON→SQLite sync.)
    static SettingsStore s(default_db_path(), /*auto_migrate=*/false);
    return s;
}

SettingsStore SettingsStore::for_home(fs::path home)
{
    // §B2 fix (v0.5.1): return by value instead of leaking a heap allocation.
    //
    // The DbPool entry (the actual sqlite3 handle) lives for the process
    // duration. The returned SettingsStore wrapper is move-constructed from
    // the local temporary; when the caller's variable goes out of scope,
    // only the lightweight path_+db_ pair is destroyed — the DbPool entry
    // is untouched.
    //
    // auto_migrate=false: tests that call for_home() on temp paths must
    // not accidentally migrate user-data JSON files.
    fs::create_directories(home);
    return SettingsStore(home / "daedalus.db", /*auto_migrate=*/false);
}

// ============================================================================
// Read
// ============================================================================
std::optional<ProviderConfig> SettingsStore::get_provider(std::string_view name) const
{
    auto row = query_one_prepared(
        *mutex_,
        *db_,
        "SELECT name, host, api_key, chat_endpoint, discovery_endpoint, "
        "timeout_seconds, plugin FROM providers WHERE name = ?",
        std::string(name));
    if (!row.has_value()) return std::nullopt;
    return row_to_provider(*row);
}

std::vector<ProviderConfig> SettingsStore::list_providers_detailed() const
{
    std::vector<ProviderConfig> out;
    auto rows = query_all_prepared(
        *mutex_,
        *db_,
        "SELECT name, host, api_key, chat_endpoint, discovery_endpoint, "
        "timeout_seconds, plugin FROM providers ORDER BY name");
    out.reserve(rows.size());
    for (const auto& row : rows) {
        out.push_back(row_to_provider(row));
    }
    return out;
}

std::optional<ModelConfig> SettingsStore::get_model(std::string_view name) const
{
    auto row = query_one_prepared(
        *mutex_,
        *db_,
        "SELECT name, provider, model_id, max_context_size, temperature "
        "FROM models WHERE name = ?",
        std::string(name));
    if (!row.has_value()) return std::nullopt;
    return row_to_model(*row);
}

std::vector<ModelConfig> SettingsStore::list_models() const
{
    std::vector<ModelConfig> out;
    auto rows = query_all_prepared(
        *mutex_,
        *db_,
        "SELECT name, provider, model_id, max_context_size, temperature FROM models");
    out.reserve(rows.size());
    for (const auto& row : rows) {
        out.push_back(row_to_model(row));
    }
    return out;
}

std::optional<ResolvedModelConfig> SettingsStore::resolve_model(std::string_view name) const
{
    auto m = get_model(name);
    if (!m.has_value()) return std::nullopt;

    auto p = get_provider(m->provider);
    if (!p.has_value()) return std::nullopt;

    ResolvedModelConfig out;
    out.name               = m->name;
    out.provider           = m->provider;
    out.model_id           = m->model_id;
    out.host               = p->host;
    out.api_key            = p->api_key;
    // §ProviderPlugins: rows written before endpoint defaults were
    // enforced (or by hosts that leave the fields blank) inherit the
    // plugin's endpoints instead of breaking the request URL.
    const auto plugin = plugin_for_row(p->plugin, p->name, p->host);
    out.chat_endpoint      = p->chat_endpoint.empty()
                                 ? plugin->chat_endpoint() : p->chat_endpoint;
    out.discovery_endpoint = p->discovery_endpoint.empty()
                                 ? plugin->models_endpoint() : p->discovery_endpoint;
    out.timeout_seconds    = p->timeout_seconds;
    out.max_context_size   = m->max_context_size;
    out.temperature        = m->temperature;
    out.plugin             = p->plugin;  // §ProviderPlugins
    return out;
}

std::string SettingsStore::get_string(std::string_view key, std::string_view def) const
{
    auto row = query_one_prepared(
        *mutex_,
        *db_,
        "SELECT value FROM kv_settings WHERE key = ?",
        std::string(key));
    if (!row.has_value()) return std::string(def);
    return row->empty() ? std::string(def) : (*row)[0];
}

bool SettingsStore::get_bool(std::string_view key, bool def) const
{
    auto v = get_string(key, "");
    if (v.empty()) return def;
    return v == "1" || v == "true" || v == "yes";
}

int SettingsStore::get_int(std::string_view key, int def) const
{
    auto v = get_string(key, "");
    if (v.empty()) return def;
    try { return std::stoi(v); } catch (...) { return def; }
}

// ============================================================================
// Write
// ============================================================================
void SettingsStore::upsert_provider(const ProviderConfig& p)
{
    // §ProviderPlugins: empty endpoint fields inherit the plugin's
    // defaults. The SQL column DEFAULTs only apply to omitted columns —
    // hosts legitimately leave these blank (e.g. CLI /provider-add), and
    // storing "" would break request URLs downstream.
    const auto plugin = plugin_for_row(p.plugin, p.name, p.host);
    const std::string chat = p.chat_endpoint.empty()
                                 ? plugin->chat_endpoint() : p.chat_endpoint;
    const std::string disc = p.discovery_endpoint.empty()
                                 ? plugin->models_endpoint() : p.discovery_endpoint;
    exec_prepared(
        *mutex_,
        *db_,
        "INSERT INTO providers(name, host, api_key, chat_endpoint, discovery_endpoint, "
        "timeout_seconds, plugin) VALUES(?, ?, ?, ?, ?, ?, ?) "
        "ON CONFLICT(name) DO UPDATE SET "
        "host=excluded.host, api_key=excluded.api_key, "
        "chat_endpoint=excluded.chat_endpoint, "
        "discovery_endpoint=excluded.discovery_endpoint, "
        "timeout_seconds=excluded.timeout_seconds, "
        "plugin=excluded.plugin",
        p.name, p.host, p.api_key, chat, disc,
        static_cast<int64_t>(p.timeout_seconds), p.plugin);
}

void SettingsStore::delete_provider(std::string_view name)
{
    if (!db_) return;

    // §webui-provider-delete: providers are referenced by models via a
    // foreign key. SQLite in this build enforces that key, so deleting a
    // provider that still has models silently fails. Cascade the delete by
    // removing the dependent models first, then the provider.
    std::lock_guard<std::recursive_mutex> lk(*mutex_);
    db_->transaction([this, name]() {
        auto stmt = db_->prepare("SELECT name FROM models WHERE provider = ?");
        stmt.bind(1, std::string(name));
        std::vector<std::string> dependent_models;
        while (stmt.step()) {
            dependent_models.push_back(stmt.columnText(0));
        }
        for (const auto& model_name : dependent_models) {
            delete_model(model_name);
        }
        exec_prepared(
            *mutex_,
            *db_,
            "DELETE FROM providers WHERE name = ?",
            std::string(name));
    });
}

void SettingsStore::upsert_model(const ModelConfig& m)
{
    exec_prepared(
        *mutex_,
        *db_,
        "INSERT INTO models(name, provider, model_id, max_context_size, temperature) "
        "VALUES(?, ?, ?, ?, ?) "
        "ON CONFLICT(name) DO UPDATE SET "
        "provider=excluded.provider, model_id=excluded.model_id, "
        "max_context_size=excluded.max_context_size, "
        "temperature=excluded.temperature",
        m.name, m.provider, m.model_id,
        static_cast<int64_t>(m.max_context_size),
        m.temperature);

    const auto image_selection = get_read_image_model_selection();
    if (image_selection.model_name == m.name
        && image_selection.provider != m.provider) {
        set_read_image_model_selection(m.provider, m.name);
    }
}

void SettingsStore::delete_model(std::string_view name)
{
    exec_prepared(
        *mutex_,
        *db_,
        "DELETE FROM models WHERE name = ?",
        std::string(name));

    // §READ-IMAGE-MODEL (2026-12-06): never leave a deleted model assigned
    // to the dedicated image role. Provider deletion reaches this same path
    // for every dependent model, so both kinds of deletion clean up safely.
    if (get_read_image_model_selection().model_name == name) {
        clear_read_image_model_selection();
    }
}

void SettingsStore::set_string(std::string_view key, std::string_view value)
{
    exec_prepared(
        *mutex_,
        *db_,
        "INSERT INTO kv_settings(key, value) VALUES(?, ?) "
        "ON CONFLICT(key) DO UPDATE SET value=excluded.value",
        std::string(key), std::string(value));
}

void SettingsStore::set_bool(std::string_view key, bool value)
{
    set_string(key, value ? "1" : "0");
}

void SettingsStore::set_int(std::string_view key, int value)
{
    set_string(key, std::to_string(value));
}

// ============================================================================
// Atomic
// ============================================================================
void SettingsStore::transaction(std::function<void(SettingsStore&)> fn)
{
    // OmniNet::DB::Database::transaction takes a no-arg lambda but our
    // API needs to pass `*this` so the callback can chain. Trampoline.
    std::lock_guard<std::recursive_mutex> lk(*mutex_);
    SettingsStore& self = *this;
    db_->transaction([&self, &fn]() { fn(self); });
}

// ============================================================================
// Introspection
// ============================================================================
fs::path SettingsStore::db_path() const noexcept { return path_; }

bool SettingsStore::has_data() const noexcept
{
    // §fix (2026-07-18): SQLite prepare/step can throw; this function is
    // noexcept, so an escaping exception would call std::terminate.
    try {
        std::lock_guard<std::recursive_mutex> lk(*mutex_);
        if (!list_models().empty()) return true;
        // Cheap kv_settings probe — one row, one column, no bindings.
        auto stmt = db_->prepare("SELECT 1 FROM kv_settings LIMIT 1");
        return stmt.step();
    } catch (...) {
        return false;
    }
}

// ============================================================================
// v0.3.5: per-project persistence (session memory + messages)
// ============================================================================
//
// Both are stored as kv_settings under namespaced keys ("mem.<sid>",
// "msg.<sid>") — same table as scalars, no schema change needed.
// Just append-only logic on top of the existing set_string/get_string.

std::string SettingsStore::get_session_memory(std::string_view session_id) const
{
    return get_string("mem." + std::string(session_id), "");
}

void SettingsStore::set_session_memory(std::string_view session_id, std::string_view json_blob)
{
    set_string("mem." + std::string(session_id), json_blob);
}

void SettingsStore::delete_session_memory(std::string_view session_id)
{
    exec_prepared(
        *mutex_,
        *db_,
        "DELETE FROM kv_settings WHERE key = ?",
        "mem." + std::string(session_id));
}

std::string SettingsStore::get_messages_json(std::string_view session_id) const
{
    return get_string("msg." + std::string(session_id), "");
}

void SettingsStore::set_messages_json(std::string_view session_id, std::string_view json_blob)
{
    set_string("msg." + std::string(session_id), json_blob);
}

void SettingsStore::delete_messages_json(std::string_view session_id)
{
    exec_prepared(
        *mutex_,
        *db_,
        "DELETE FROM kv_settings WHERE key = ?",
        "msg." + std::string(session_id));
}

// ============================================================================
// v0.5.0: AgentImpl direct-wiring accessors
// ============================================================================

std::string SettingsStore::get_default_model_name() const
{
    return get_string("default_model_name", "");
}

void SettingsStore::set_default_model_name(std::string_view name)
{
    set_string("default_model_name", name);
}

std::string SettingsStore::get_current_provider() const
{
    return get_string("current_provider", "");
}

void SettingsStore::set_current_provider(std::string_view provider)
{
    set_string("current_provider", provider);
}

ReadImageModelSelection SettingsStore::get_read_image_model_selection() const
{
    return {
        .provider = get_string("read_image_provider", ""),
        .model_name = get_string("read_image_model_name", ""),
    };
}

void SettingsStore::set_read_image_model_selection(
    std::string_view provider, std::string_view model_name)
{
    if (provider.empty() && model_name.empty()) {
        clear_read_image_model_selection();
        return;
    }
    if (provider.empty() || model_name.empty()) {
        throw std::invalid_argument(
            "read_image provider and model must be supplied together");
    }

    const auto resolved = resolve_model(model_name);
    if (!resolved) {
        throw std::invalid_argument(
            "read_image model is not configured or its provider is missing: "
            + std::string(model_name));
    }
    if (resolved->provider != provider) {
        throw std::invalid_argument(
            "read_image model '" + std::string(model_name)
            + "' belongs to provider '" + resolved->provider
            + "', not '" + std::string(provider) + "'");
    }

    auto write_pair = [&](SettingsStore& store) {
        store.set_string("read_image_provider", provider);
        store.set_string("read_image_model_name", model_name);
    };
    // delete_provider() and host registry edits may already be inside a
    // transaction. Join that transaction instead of nesting BEGIN statements.
    if (db_ && sqlite3_get_autocommit(db_->handle()) == 0) {
        write_pair(*this);
    } else {
        transaction(write_pair);
    }
}

void SettingsStore::clear_read_image_model_selection()
{
    auto clear_pair = [](SettingsStore& store) {
        store.set_string("read_image_provider", "");
        store.set_string("read_image_model_name", "");
    };
    if (db_ && sqlite3_get_autocommit(db_->handle()) == 0) {
        clear_pair(*this);
    } else {
        transaction(clear_pair);
    }
}

std::optional<ResolvedModelConfig>
SettingsStore::resolve_read_image_model() const
{
    const auto selection = get_read_image_model_selection();
    if (selection.empty()
        || selection.provider.empty() || selection.model_name.empty()) {
        return std::nullopt;
    }

    auto resolved = resolve_model(selection.model_name);
    if (!resolved || resolved->provider != selection.provider) {
        return std::nullopt;
    }
    return resolved;
}

ThinkingLevel SettingsStore::get_read_image_thinking_level() const
{
    return thinking_level_from_string(
        get_string("read_image_thinking_level", "default"));
}

void SettingsStore::set_read_image_thinking_level(ThinkingLevel level)
{
    const char* persisted = nullptr;
    switch (level) {
        case ThinkingLevel::Default: persisted = "default"; break;
        case ThinkingLevel::None:    persisted = "none"; break;
        case ThinkingLevel::Low:     persisted = "low"; break;
        case ThinkingLevel::High:    persisted = "high"; break;
        case ThinkingLevel::Max:     persisted = "max"; break;
        default:
            throw std::invalid_argument("invalid read_image thinking level");
    }
    set_string("read_image_thinking_level", persisted);
}

std::vector<std::string> SettingsStore::list_providers() const
{
    std::vector<std::string> out;
    auto rows = query_all_prepared(
        *mutex_,
        *db_,
        "SELECT name FROM providers ORDER BY name");
    out.reserve(rows.size());
    for (const auto& row : rows) {
        if (!row.empty() && !row[0].empty()) {
            out.push_back(row[0]);
        }
    }
    return out;
}

bool SettingsStore::get_auto_approve() const
{
    return get_bool("auto_approve", false);
}

void SettingsStore::set_auto_approve(bool value)
{
    set_bool("auto_approve", value);
}

int SettingsStore::get_max_context_size_for_model(std::string_view model_name) const
{
    // 1. Check if the user has set an explicit max_context_size for this model.
    auto m = get_model(model_name);
    if (m.has_value() && m->max_context_size > 0) {
        return m->max_context_size;
    }

    // 2. §ProviderPlugins Phase 3: ask the provider's plugin — its static
    //    model table is the source of truth for its own models. An explicit
    //    `plugin` hint on the provider row wins; otherwise auto-detect from
    //    the provider name / host.
    if (m.has_value()) {
        if (auto p = get_provider(m->provider)) {
            const auto plugin = plugin_for_row(p->plugin, p->name, p->host);
            if (const auto n = plugin->context_size_for(m->model_id); n > 0) {
                return static_cast<int>(n);
            }
            if (const auto n = plugin->context_size_for(model_name); n > 0) {
                return static_cast<int>(n);
            }
        }
    }

    // 3. Fall back to the built-in default for known models (covers
    //    plugin-less providers: OpenAI / Anthropic / DeepSeek).
    int builtin = builtin_max_context_size(model_name);
    if (builtin > 0) return builtin;

    // 4. Ultimate fallback: 1M tokens (generous for unknown models).
    return 1000000;
}

std::vector<ThinkingLevel> SettingsStore::supported_thinking_levels_for_model(
    std::string_view model_name) const
{
    const auto resolved = resolve_model(model_name);
    if (!resolved) return {};
    return plugin_for_row(resolved->plugin, resolved->provider, resolved->host)
        ->supported_thinking_levels(resolved->model_id);
}

int SettingsStore::get_max_agent_iterations() const
{
    return get_int("max_agent_iterations", 100);
}

size_t SettingsStore::get_max_tool_result_size() const
{
    return static_cast<size_t>(get_int("max_tool_result_size", 10000));
}

size_t SettingsStore::get_max_request_size() const
{
    return static_cast<size_t>(get_int("max_request_size", 4000000));
}

size_t SettingsStore::get_max_response_size() const
{
    return static_cast<size_t>(get_int("max_response_size", 5000000));
}

int SettingsStore::get_compression_ratio_percent() const
{
    constexpr int default_percent = 80;
    const int value = get_int("compression_ratio_percent", default_percent);
    if (value < 50 || value > 90 || value % 10 != 0) {
        LOG_WARNING("Invalid compression_ratio_percent="
                    + std::to_string(value)
                    + "; using default 80 (allowed: 50, 60, 70, 80, 90)");
        return default_percent;
    }
    return value;
}

std::filesystem::path SettingsStore::get_second_brain_directory() const
{
    const fs::path default_path = Paths::global().user_data_root() / "brain";
    const std::string configured = get_string("second_brain_directory", "");
    if (configured.empty()) return default_path;

    const fs::path path(configured);
    if (!path.is_absolute()) {
        LOG_WARNING("Invalid second_brain_directory='" + configured
                    + "'; using default " + default_path.string()
                    + " (an absolute path is required)");
        return default_path;
    }
    return path.lexically_normal();
}

int SettingsStore::get_mcp_tool_schema_soft_cap_percent() const
{
    return get_int("mcp_tool_schema_soft_cap_percent", 5);
}

void SettingsStore::set_max_agent_iterations(int v)        { set_int("max_agent_iterations", v); }
void SettingsStore::set_max_tool_result_size(size_t v)    { set_int("max_tool_result_size", static_cast<int>(v)); }
void SettingsStore::set_max_request_size(size_t v)         { set_int("max_request_size", static_cast<int>(v)); }
void SettingsStore::set_max_response_size(size_t v)        { set_int("max_response_size", static_cast<int>(v)); }
void SettingsStore::set_compression_ratio_percent(int v)
{
    if (v < 50 || v > 90 || v % 10 != 0) {
        throw std::invalid_argument(
            "compression_ratio_percent must be one of 50, 60, 70, 80, 90");
    }
    set_int("compression_ratio_percent", v);
}
void SettingsStore::set_second_brain_directory(const std::filesystem::path& path)
{
    if (path.empty() || !path.is_absolute()) {
        throw std::invalid_argument(
            "second_brain_directory must be a non-empty absolute path");
    }
    set_string("second_brain_directory", path.lexically_normal().string());
}
void SettingsStore::set_mcp_tool_schema_soft_cap_percent(int v) { set_int("mcp_tool_schema_soft_cap_percent", v); }

ServerErrorSettings SettingsStore::get_server_error_settings() const
{
    ServerErrorSettings s;
    s.enabled = get_bool("server_error_enabled", s.enabled);
    s.initial_wait_seconds = get_int("server_error_initial_wait_seconds", s.initial_wait_seconds);
    s.max_wait_seconds = get_int("server_error_max_wait_seconds", s.max_wait_seconds);
    // §B24 fix: stod on user-provided string can throw — guard it.
    try {
        s.backoff_multiplier = std::stod(
            get_string("server_error_backoff_multiplier",
                       std::to_string(s.backoff_multiplier)));
    } catch (...) {
        // Leave default value in place — settings were corrupt / unparseable.
    }
    s.max_retries_per_call = get_int("server_error_max_retries_per_call", s.max_retries_per_call);
    return s;
}

// ============================================================================
// v0.5.0: Serper.dev API key (serper_config table, singleton row id=1)
// ============================================================================

std::string SettingsStore::get_serper_api_key() const {
    if (!db_) return {};
    try {
        // Singleton row (id=1); if missing, return empty.
        auto result = query_one_prepared(*mutex_, *db_,
            "SELECT api_key FROM serper_config WHERE id = 1");
        if (!result || result->empty()) return {};
        return (*result)[0];
    } catch (const std::exception& e) {
        LOG_WARNING("SettingsStore::get_serper_api_key failed: "
                    + std::string(e.what()));
        return {};
    }
}

void SettingsStore::set_serper_api_key(std::string_view api_key) {
    if (!db_) return;
    try {
        exec_prepared(*mutex_, *db_,
            "INSERT INTO serper_config(id, api_key) VALUES (1, ?) "
            "ON CONFLICT(id) DO UPDATE SET api_key = excluded.api_key",
            std::string(api_key));
    } catch (const std::exception& e) {
        LOG_WARNING("SettingsStore::set_serper_api_key failed: "
                    + std::string(e.what()));
    }
}

// ============================================================================
// §SEARXNG-CORE (schema v7): SearXNG instance config (searxng_config table,
// singleton row id=1)
// ============================================================================

SearxngSettings SettingsStore::get_searxng_settings() const {
    SearxngSettings out;
    if (!db_) return out;
    try {
        // Singleton row (id=1); if missing, return defaults.
        auto result = query_one_prepared(*mutex_, *db_,
            "SELECT base_url, username, password, enabled "
            "FROM searxng_config WHERE id = 1");
        if (!result || result->size() < 4) return out;
        out.base_url = (*result)[0];
        out.username = (*result)[1];
        out.password = (*result)[2];
        out.enabled  = ((*result)[3] != "0");
        return out;
    } catch (const std::exception& e) {
        LOG_WARNING("SettingsStore::get_searxng_settings failed: "
                    + std::string(e.what()));
        return SearxngSettings{};
    }
}

void SettingsStore::set_searxng_settings(const SearxngSettings& settings) {
    if (!db_) return;
    try {
        exec_prepared(*mutex_, *db_,
            "INSERT INTO searxng_config(id, base_url, username, password, enabled) "
            "VALUES (1, ?, ?, ?, ?) "
            "ON CONFLICT(id) DO UPDATE SET "
            "base_url = excluded.base_url, "
            "username = excluded.username, "
            "password = excluded.password, "
            "enabled  = excluded.enabled",
            settings.base_url, settings.username, settings.password,
            settings.enabled ? 1 : 0);
    } catch (const std::exception& e) {
        LOG_WARNING("SettingsStore::set_searxng_settings failed: "
                    + std::string(e.what()));
    }
}

// ============================================================================
// §WEB-SEARCH-CORE (schema v8): unified web_search provider registry
// ============================================================================

std::vector<WebSearchProviderSettings>
SettingsStore::get_web_search_providers() const {
    std::vector<WebSearchProviderSettings> out;
    if (!db_) return out;
    try {
        auto rows = query_all_prepared(*mutex_, *db_,
            "SELECT name, enabled, api_key, base_url, username, password,"
            " priority FROM web_search_providers ORDER BY priority ASC");
        out.reserve(rows.size());
        for (const auto& r : rows) {
            if (r.size() < 7) continue;
            WebSearchProviderSettings p;
            p.name     = r[0];
            p.enabled  = (r[1] != "0");
            p.api_key  = r[2];
            p.base_url = r[3];
            p.username = r[4];
            p.password = r[5];
            try { p.priority = std::stoi(r[6]); }
            catch (...) { p.priority = 0; }
            out.push_back(std::move(p));
        }
    } catch (const std::exception& e) {
        LOG_WARNING("SettingsStore::get_web_search_providers failed: "
                    + std::string(e.what()));
        return {};
    }
    return out;
}

void SettingsStore::set_web_search_provider(
    const WebSearchProviderSettings& settings) {
    if (!db_) return;
    try {
        exec_prepared(*mutex_, *db_,
            "INSERT INTO web_search_providers"
            "(name, enabled, api_key, base_url, username, password, priority) "
            "VALUES (?, ?, ?, ?, ?, ?, ?) "
            "ON CONFLICT(name) DO UPDATE SET "
            "enabled  = excluded.enabled, "
            "api_key  = excluded.api_key, "
            "base_url = excluded.base_url, "
            "username = excluded.username, "
            "password = excluded.password, "
            "priority = excluded.priority",
            settings.name,
            settings.enabled ? 1 : 0,
            settings.api_key, settings.base_url, settings.username,
            settings.password, settings.priority);
    } catch (const std::exception& e) {
        LOG_WARNING("SettingsStore::set_web_search_provider failed: "
                    + std::string(e.what()));
    }
}

// ============================================================================
// v0.5.0: MCP server registry
// ============================================================================
//
// These accessors store McpServer entries in the `mcp_servers` table.
// Hosts (or McpServerManager) call list_mcp_servers() on startup to
// load the user's configured MCP servers, replacing the old JSON file
// path. The one-shot JSON→SQLite migration is handled by daedalus-cli's
// --migrate-data flag (see src/tools/migrate.cpp).

namespace {
SettingsStore::McpServer row_to_mcp(const std::vector<std::string>& r)
{
    // SELECT order: name, transport, command, args_json, env_json, url,
    //               bearer_token, description, enabled
    SettingsStore::McpServer s;
    if (r.size() < 9) return s;
    s.name         = r[0];
    s.transport    = r[1].empty() ? "stdio" : r[1];
    s.command      = r[2];
    s.url          = r[5];
    s.bearer_token = r[6];
    s.description  = r[7];
    s.enabled      = (r[8] == "1" || r[8] == "true");
    if (!r[3].empty()) {
        try {
            auto j = nlohmann::json::parse(r[3]);
            if (j.is_array()) {
                for (const auto& a : j) s.args.push_back(a.get<std::string>());
            }
        } catch (...) { /* leave empty */ }
    }
    if (!r[4].empty()) {
        try {
            auto j = nlohmann::json::parse(r[4]);
            if (j.is_object()) {
                for (auto it = j.begin(); it != j.end(); ++it) {
                    s.env[it.key()] = it.value().get<std::string>();
                }
            }
        } catch (...) { /* leave empty */ }
    }
    return s;
}
}  // anonymous namespace

std::optional<SettingsStore::McpServer> SettingsStore::get_mcp_server(std::string_view name) const
{
    auto row = query_one_prepared(
        *mutex_,
        *db_,
        "SELECT name, transport, command, args_json, env_json, url, "
        "bearer_token, description, enabled FROM mcp_servers WHERE name = ?",
        std::string(name));
    if (!row.has_value()) return std::nullopt;
    return row_to_mcp(*row);
}

std::vector<SettingsStore::McpServer> SettingsStore::list_mcp_servers() const
{
    std::vector<McpServer> out;
    auto rows = query_all_prepared(
        *mutex_,
        *db_,
        "SELECT name, transport, command, args_json, env_json, url, "
        "bearer_token, description, enabled FROM mcp_servers ORDER BY name");
    out.reserve(rows.size());
    for (const auto& row : rows) {
        out.push_back(row_to_mcp(row));
    }
    return out;
}

void SettingsStore::upsert_mcp_server(const McpServer& s)
{
    nlohmann::json args_j = s.args;
    nlohmann::json env_j  = s.env;
    exec_prepared(
        *mutex_,
        *db_,
        "INSERT INTO mcp_servers(name, transport, command, args_json, env_json, "
        "url, bearer_token, description, enabled) VALUES(?, ?, ?, ?, ?, ?, ?, ?, ?) "
        "ON CONFLICT(name) DO UPDATE SET "
        "transport=excluded.transport, command=excluded.command, "
        "args_json=excluded.args_json, env_json=excluded.env_json, "
        "url=excluded.url, bearer_token=excluded.bearer_token, "
        "description=excluded.description, enabled=excluded.enabled",
        s.name, s.transport, s.command,
        args_j.dump(), env_j.dump(),
        s.url, s.bearer_token, s.description,
        static_cast<int>(s.enabled));
}

void SettingsStore::delete_mcp_server(std::string_view name)
{
    exec_prepared(
        *mutex_,
        *db_,
        "DELETE FROM mcp_servers WHERE name = ?",
        std::string(name));
}

// ============================================================================
// §TASK-2026-09-21-01 (schema v6): vault_entries raw row accessors.
// Crypto lives in daedalus::SecretsVault (src/core/Vault.cpp) — these
// accessors only move opaque base64 blobs in/out of the table.
// ============================================================================

void SettingsStore::upsert_vault_row(const VaultRow& r)
{
    exec_prepared(
        *mutex_,
        *db_,
        "INSERT INTO vault_entries(name, kind, description, nonce_b64, "
        "payload_b64, created_at, updated_at) VALUES(?, ?, ?, ?, ?, ?, ?) "
        "ON CONFLICT(name) DO UPDATE SET "
        "kind=excluded.kind, description=excluded.description, "
        "nonce_b64=excluded.nonce_b64, payload_b64=excluded.payload_b64, "
        "updated_at=excluded.updated_at",
        r.name, r.kind, r.description, r.nonce_b64, r.payload_b64,
        r.created_at, r.updated_at);
}

namespace {
SettingsStore::VaultRow vault_row_from(const std::vector<std::string>& r)
{
    // SELECT order: name, kind, description, nonce_b64, payload_b64,
    //               created_at, updated_at
    SettingsStore::VaultRow row;
    if (r.size() >= 7) {
        row.name        = r[0];
        row.kind        = r[1];
        row.description = r[2];
        row.nonce_b64   = r[3];
        row.payload_b64 = r[4];
        row.created_at  = r[5];
        row.updated_at  = r[6];
    }
    return row;
}
constexpr const char* kVaultCols =
    "name, kind, description, nonce_b64, payload_b64, created_at, "
    "updated_at FROM vault_entries";
}  // namespace

std::optional<SettingsStore::VaultRow>
SettingsStore::get_vault_row(std::string_view name) const
{
    auto row = query_one_prepared(
        *mutex_, *db_,
        std::string("SELECT ") + kVaultCols + " WHERE name = ?",
        std::string(name));
    if (!row) return std::nullopt;
    return vault_row_from(*row);
}

std::vector<SettingsStore::VaultRow> SettingsStore::list_vault_rows() const
{
    auto rows = query_all_prepared(
        *mutex_, *db_,
        std::string("SELECT ") + kVaultCols + " ORDER BY name");
    std::vector<VaultRow> out;
    out.reserve(rows.size());
    for (const auto& r : rows) out.push_back(vault_row_from(r));
    return out;
}

void SettingsStore::delete_vault_row(std::string_view name)
{
    exec_prepared(
        *mutex_, *db_,
        "DELETE FROM vault_entries WHERE name = ?",
        std::string(name));
}

// ============================================================================
// §SECOND-BRAIN (schema v10): brain_notes / brain_fts raw row accessors.
// File I/O and frontmatter parsing live in daedalus::SecondBrain — these
// accessors only move rows in/out of the index tables.
// ============================================================================

void SettingsStore::upsert_brain_note(const BrainNoteRow& r,
                                      std::string_view body)
{
    std::lock_guard<std::recursive_mutex> lk(*mutex_);
    auto write = [&] {
        // Metadata row (UPSERT preserves nothing — every field is rewritten
        // from the file, which is the source of truth).
        exec_prepared(
            *mutex_, *db_,
            "INSERT INTO brain_notes(id, folder, title, tags, created, updated,"
            " mtime, size) VALUES(?, ?, ?, ?, ?, ?, ?, ?) "
            "ON CONFLICT(id) DO UPDATE SET "
            "folder=excluded.folder, title=excluded.title, tags=excluded.tags, "
            "created=excluded.created, updated=excluded.updated, "
            "mtime=excluded.mtime, size=excluded.size",
            r.id, r.folder, r.title, r.tags, r.created, r.updated,
            r.mtime, r.size);

        // FTS5 rows have no UNIQUE constraint to conflict on, so delete-then-
        // insert is the idempotent upsert for the full-text index. Metadata
        // and FTS must commit together: reindex already supplies an outer
        // transaction, while standalone callers get one here.
        exec_prepared(
            *mutex_, *db_,
            "DELETE FROM brain_fts WHERE id = ?",
            r.id);
        exec_prepared(
            *mutex_, *db_,
            "INSERT INTO brain_fts(id, title, tags, body) VALUES(?, ?, ?, ?)",
            r.id, r.title, r.tags, std::string(body));
    };
    if (db_->inTransaction()) {
        write();
    } else {
        db_->transaction(write);
    }
}

namespace {
SettingsStore::BrainNoteRow brain_row_from(const std::vector<std::string>& r)
{
    // SELECT order: id, folder, title, tags, created, updated, mtime, size
    SettingsStore::BrainNoteRow row;
    if (r.size() >= 8) {
        row.id      = r[0];
        row.folder  = r[1];
        row.title   = r[2];
        row.tags    = r[3];
        row.created = r[4];
        row.updated = r[5];
        try { row.mtime = std::stoll(r[6]); } catch (...) { row.mtime = 0; }
        try { row.size  = std::stoll(r[7]); } catch (...) { row.size  = 0; }
    }
    return row;
}

constexpr const char* kBrainNoteCols =
    "id, folder, title, tags, created, updated, mtime, size";
}  // anonymous namespace

std::optional<SettingsStore::BrainNoteRow>
SettingsStore::get_brain_note(std::string_view id) const
{
    auto row = query_one_prepared(
        *mutex_, *db_,
        std::string("SELECT ") + kBrainNoteCols +
            " FROM brain_notes WHERE id = ?",
        std::string(id));
    if (!row.has_value()) return std::nullopt;
    return brain_row_from(*row);
}

std::vector<SettingsStore::BrainNoteRow>
SettingsStore::list_brain_notes(std::string_view folder, int limit) const
{
    std::vector<std::vector<std::string>> rows;
    if (folder.empty()) {
        rows = query_all_prepared(
            *mutex_, *db_,
            std::string("SELECT ") + kBrainNoteCols +
                " FROM brain_notes ORDER BY updated DESC LIMIT " +
                std::to_string(limit));
    } else {
        // limit is an int parameter bound by us — but the folder filter
        // needs a bound string, so use a prepared query with two params.
        std::lock_guard<std::recursive_mutex> lk(*mutex_);
        auto stmt = db_->prepare(
            std::string("SELECT ") + kBrainNoteCols +
            " FROM brain_notes WHERE folder = ?"
            " ORDER BY updated DESC LIMIT ?");
        stmt.bind(1, std::string(folder));
        stmt.bind(2, limit);
        while (stmt.step()) {
            std::vector<std::string> row;
            for (int i = 0; i < stmt.columnCount(); ++i)
                row.push_back(stmt.columnText(i));
            rows.push_back(std::move(row));
        }
        throw_on_step_error(db_, SQLITE_DONE);
    }
    std::vector<BrainNoteRow> out;
    out.reserve(rows.size());
    for (const auto& r : rows) out.push_back(brain_row_from(r));
    return out;
}

std::vector<SettingsStore::BrainNoteRow>
SettingsStore::all_brain_notes() const
{
    auto rows = query_all_prepared(
        *mutex_, *db_,
        std::string("SELECT ") + kBrainNoteCols + " FROM brain_notes");
    std::vector<BrainNoteRow> out;
    out.reserve(rows.size());
    for (const auto& r : rows) out.push_back(brain_row_from(r));
    return out;
}

std::vector<SettingsStore::BrainSearchHit>
SettingsStore::search_brain_notes(std::string_view fts_query, int limit) const
{
    // snippet(brain_fts, 3, ...) — column 3 is `body`. bm25() ranks title
    // and tags matches above body matches via the column weights.
    std::lock_guard<std::recursive_mutex> lk(*mutex_);
    auto stmt = db_->prepare(
        "SELECT brain_notes.id, brain_notes.folder, brain_notes.title,"
        " brain_notes.tags, brain_notes.created, brain_notes.updated,"
        " brain_notes.mtime, brain_notes.size,"
        " snippet(brain_fts, 3, '**', '**', ' … ', 12) AS snip,"
        " bm25(brain_fts, 0.0, 10.0, 5.0, 1.0) AS rank"
        " FROM brain_fts"
        " JOIN brain_notes ON brain_notes.id = brain_fts.id"
        " WHERE brain_fts MATCH ?"
        " ORDER BY rank"
        " LIMIT ?");
    stmt.bind(1, std::string(fts_query));
    stmt.bind(2, limit);

    std::vector<BrainSearchHit> out;
    while (stmt.step()) {
        std::vector<std::string> row;
        for (int i = 0; i < stmt.columnCount(); ++i)
            row.push_back(stmt.columnText(i));
        BrainSearchHit hit;
        hit.note = brain_row_from(row);   // first 8 columns, same order
        if (row.size() >= 10) {
            hit.snippet = row[8];
            try { hit.rank = std::stod(row[9]); } catch (...) {}
        }
        out.push_back(std::move(hit));
    }
    throw_on_step_error(db_, SQLITE_DONE);
    return out;
}

void SettingsStore::delete_brain_note(std::string_view id)
{
    std::lock_guard<std::recursive_mutex> lk(*mutex_);
    auto write = [&] {
        exec_prepared(
            *mutex_, *db_,
            "DELETE FROM brain_fts WHERE id = ?",
            std::string(id));
        exec_prepared(
            *mutex_, *db_,
            "DELETE FROM brain_notes WHERE id = ?",
            std::string(id));
    };
    if (db_->inTransaction()) {
        write();
    } else {
        db_->transaction(write);
    }
}

bool SettingsStore::has_mcp_servers() const noexcept
{
    // §fix (2026-07-18): SQLite prepare/step can throw; this function is
    // noexcept, so an escaping exception would call std::terminate.
    try {
        std::lock_guard<std::recursive_mutex> lk(*mutex_);
        auto stmt = db_->prepare("SELECT 1 FROM mcp_servers LIMIT 1");
        return stmt.step();
    } catch (...) {
        return false;
    }
}

} // namespace daedalus
