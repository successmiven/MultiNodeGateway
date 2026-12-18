#include "db.h"
#include <windows.h>
#include <shlobj.h>
#include <cstdio>

// sqlite3_column_text returns NULL for SQL NULL and building a std::string
// from (const char*)nullptr is UB. Columns carry DEFAULT '' but hand-edited
// or legacy rows can still hold NULL, so every text column goes through here.
static std::string colStr(sqlite3_stmt* st, int col) {
    const unsigned char* t = sqlite3_column_text(st, col);
    return t ? std::string((const char*)t) : std::string();
}

void Db::upsertModelMap(const ModelMapping& m) {
    std::lock_guard<std::mutex> lk(mu_);
    sqlite3_stmt* st;
    if (m.id > 0) {
        sqlite3_prepare_v2(db_, "UPDATE model_map SET public_name=?, node_id=?, upstream_model=? WHERE id=?", -1, &st, nullptr);
        sqlite3_bind_text(st, 1, m.publicName.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(st, 2, m.nodeId);
        sqlite3_bind_text(st, 3, m.upstreamModel.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(st, 4, m.id);
        sqlite3_step(st);
        sqlite3_finalize(st);
    } else {
        sqlite3_prepare_v2(db_, "INSERT INTO model_map (public_name, node_id, upstream_model) VALUES (?,?,?)", -1, &st, nullptr);
        sqlite3_bind_text(st, 1, m.publicName.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(st, 2, m.nodeId);
        sqlite3_bind_text(st, 3, m.upstreamModel.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_step(st);
        sqlite3_finalize(st);
    }
}

std::vector<ModelMapping> Db::listModelMaps() const {
    std::lock_guard<std::mutex> lk(mu_);
    std::vector<ModelMapping> out;
    sqlite3_stmt* st;
    sqlite3_prepare_v2(db_, "SELECT id, public_name, node_id, upstream_model FROM model_map ORDER BY id", -1, &st, nullptr);
    while (sqlite3_step(st) == SQLITE_ROW) {
        ModelMapping m;
        m.id = (int)sqlite3_column_int64(st, 0);
        m.publicName = colStr(st, 1);
        m.nodeId = (int)sqlite3_column_int(st, 2);
        m.upstreamModel = colStr(st, 3);
        out.push_back(m);
    }
    sqlite3_finalize(st);
    return out;
}

void Db::removeModelMap(int id) {
    std::lock_guard<std::mutex> lk(mu_);
    sqlite3_stmt* st;
    sqlite3_prepare_v2(db_, "DELETE FROM model_map WHERE id=?", -1, &st, nullptr);
    sqlite3_bind_int64(st, 1, id);
    sqlite3_step(st);
    sqlite3_finalize(st);
}

ModelMapping Db::findModelMap(const std::string& publicName) const {
    std::lock_guard<std::mutex> lk(mu_);
    ModelMapping m;
    sqlite3_stmt* st;
    sqlite3_prepare_v2(db_, "SELECT id, public_name, node_id, upstream_model FROM model_map WHERE public_name=?", -1, &st, nullptr);
    sqlite3_bind_text(st, 1, publicName.c_str(), -1, SQLITE_TRANSIENT);
    if (sqlite3_step(st) == SQLITE_ROW) {
        m.id = (int)sqlite3_column_int64(st, 0);
        m.publicName = colStr(st, 1);
        m.nodeId = (int)sqlite3_column_int(st, 2);
        m.upstreamModel = colStr(st, 3);
    }
    sqlite3_finalize(st);
    return m;
}

std::string DbDir() {
    char path[MAX_PATH];
    if (SUCCEEDED(SHGetFolderPathA(NULL, CSIDL_APPDATA, NULL, 0, path))) {
        std::string d = std::string(path) + "\\MultiNodeGateway";
        CreateDirectoryA(d.c_str(), NULL);
        return d;
    }
    return ".";
}

// Wall-clock milliseconds since the Unix epoch. Using GetTickCount64() here
// (system uptime) made every stored timestamp meaningless across reboots and
// showed up as 1970 in the UI.
int64_t NowMs() {
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    ULARGE_INTEGER u;
    u.LowPart = ft.dwLowDateTime;
    u.HighPart = ft.dwHighDateTime;
    // 100-ns intervals since 1601-01-01 -> ms since 1970-01-01
    return (int64_t)((u.QuadPart - 116444736000000000ULL) / 10000ULL);
}

Db::Db(const std::string& path) {
    sqlite3_open_v2(path.c_str(), &db_, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr);
    if (!db_) {  return; }
    sqlite3_exec(db_, "PRAGMA journal_mode=WAL;", nullptr, nullptr, nullptr);
    sqlite3_exec(db_, "PRAGMA busy_timeout=5000;", nullptr, nullptr, nullptr);
    const char* schema =
        "CREATE TABLE IF NOT EXISTS model_map (id INTEGER PRIMARY KEY AUTOINCREMENT, public_name TEXT UNIQUE NOT NULL, node_id INTEGER NOT NULL DEFAULT 0, upstream_model TEXT NOT NULL);"
        "CREATE TABLE IF NOT EXISTS nodes ("
        " id INTEGER PRIMARY KEY AUTOINCREMENT,"
        " name TEXT NOT NULL,"
        " base_url TEXT NOT NULL,"
        " api_key TEXT DEFAULT '',"
        " extra_headers TEXT DEFAULT '{}',"
        " priority INTEGER DEFAULT 100,"
        " enabled INTEGER DEFAULT 1,"
        " protocol TEXT DEFAULT 'openai');"
        "CREATE TABLE IF NOT EXISTS requests ("
        " id INTEGER PRIMARY KEY AUTOINCREMENT,"
        " ts INTEGER NOT NULL,"
        " node_id INTEGER,"
        " node_name TEXT,"
        " model TEXT,"
        " status INTEGER,"
        " prompt_tokens INTEGER DEFAULT 0,"
        " completion_tokens INTEGER DEFAULT 0,"
        " stream INTEGER DEFAULT 0,"
        " error TEXT DEFAULT '',"
        " upstream_model TEXT DEFAULT '',"
        " req_body TEXT DEFAULT '',"
        " resp_body TEXT DEFAULT '',"
        // Body sizes are stored explicitly. Calling length(req_body) in the UI's
        // 1s poll forced SQLite to read every body in full (~2GB here) and cost
        // >1s per tick, which is what made the whole window stutter.
        " req_len INTEGER DEFAULT 0,"
        " resp_len INTEGER DEFAULT 0,"
        " finished INTEGER DEFAULT 1);"
        "CREATE TABLE IF NOT EXISTS settings ("
        " k TEXT PRIMARY KEY,"
        " v TEXT NOT NULL DEFAULT '');"
        "CREATE INDEX IF NOT EXISTS idx_requests_ts ON requests(ts DESC);"
        // nodeStats() groups by node_id on every UI refresh; without this the
        // entire requests table is scanned on each tick.
        "CREATE INDEX IF NOT EXISTS idx_requests_node ON requests(node_id);"
        // Covering index for the UI's 1s poll. finished/req_len/resp_len are
        // declared AFTER the multi-MB body columns, so selecting them from the
        // table forces SQLite to walk every body (measured 740ms per call);
        // answered entirely from this index it is ~0.3ms.
        "CREATE INDEX IF NOT EXISTS idx_requests_meta ON requests("
        " ts DESC, id, node_id, node_name, model, status, prompt_tokens,"
        " completion_tokens, stream, error, upstream_model, finished, req_len, resp_len);";
    char* errmsg = nullptr;
    if (sqlite3_exec(db_, schema, nullptr, nullptr, &errmsg) != SQLITE_OK) {
        fprintf(stderr, "[db] schema error: %s\n", errmsg ? errmsg : "?");
        sqlite3_free(errmsg);
    }
    // Migrate databases created by earlier builds: CREATE TABLE IF NOT EXISTS
    // will not add columns to a table that already exists.
    migrate();
}

void Db::migrate() {
    // Additive migrations. The third field is the SQL type; `finished` is an
    // integer flag, everything else is text.
    const char* wanted[][3] = {
        { "requests", "upstream_model", "TEXT DEFAULT ''" },
        { "requests", "req_body",       "TEXT DEFAULT ''" },
        { "requests", "resp_body",      "TEXT DEFAULT ''" },
        { "requests", "finished",       "INTEGER DEFAULT 1" },
        { "requests", "req_len",        "INTEGER DEFAULT 0" },
        { "requests", "resp_len",       "INTEGER DEFAULT 0" },
        { "nodes",    "protocol",       "TEXT DEFAULT 'openai'" },
    };
    for (auto& w : wanted) {
        std::string sql = std::string("ALTER TABLE ") + w[0] +
                          " ADD COLUMN " + w[1] + " " + w[2];
        char* errmsg = nullptr;
        if (sqlite3_exec(db_, sql.c_str(), nullptr, nullptr, &errmsg) != SQLITE_OK) {
            // "duplicate column name" is the expected outcome once migrated.
            std::string e = errmsg ? errmsg : "";
            if (e.find("duplicate column") == std::string::npos) {
                fprintf(stderr, "[db] migrate %s.%s: %s\n", w[0], w[1], e.c_str());
            }
            sqlite3_free(errmsg);
        }
    }

    // Backfill the body-size columns for rows written by older builds. Bounded to
    // the most recent rows: a full scan of a multi-GB body table would stall
    // startup for a long time, and only recent rows are ever shown.
    {
        const char* backfill =
            "UPDATE requests SET "
            "  req_len  = length(COALESCE(req_body,'')),"
            "  resp_len = length(COALESCE(resp_body,'')) "
            "WHERE id IN (SELECT id FROM requests ORDER BY ts DESC LIMIT 2000) "
            "  AND (req_len = 0 OR resp_len = 0) "
            "  AND (COALESCE(req_body,'') <> '' OR COALESCE(resp_body,'') <> '');";
        char* errmsg = nullptr;
        if (sqlite3_exec(db_, backfill, nullptr, nullptr, &errmsg) != SQLITE_OK) {
            fprintf(stderr, "[db] backfill body sizes: %s\n", errmsg ? errmsg : "?");
            sqlite3_free(errmsg);
        }
    }

    // `requests` historically had no primary key, so a row could not be updated
    // in place (needed to show a stream immediately then finalise its tokens).
    // SQLite cannot ADD a PRIMARY KEY column, so rebuild the table when it is
    // missing and re-key the existing rows.
    {
        bool hasId = false;
        sqlite3_stmt* st = nullptr;
        if (sqlite3_prepare_v2(db_, "PRAGMA table_info(requests)", -1, &st, nullptr) == SQLITE_OK) {
            while (sqlite3_step(st) == SQLITE_ROW) {
                const unsigned char* n = sqlite3_column_text(st, 1);
                if (n && std::string((const char*)n) == "id") { hasId = true; break; }
            }
            sqlite3_finalize(st);
        }
        if (!hasId) {
            // req_len/resp_len must be carried over: the additive ALTERs above
            // already added them to the old table, and DROP TABLE would take
            // the covering index (and the columns) with it, breaking every
            // logRequest INSERT for the rest of the session.
            const char* rebuild =
                "PRAGMA foreign_keys=off;"
                "BEGIN;"
                "CREATE TABLE requests_new ("
                " id INTEGER PRIMARY KEY AUTOINCREMENT,"
                " ts INTEGER NOT NULL, node_id INTEGER, node_name TEXT, model TEXT,"
                " status INTEGER, prompt_tokens INTEGER DEFAULT 0,"
                " completion_tokens INTEGER DEFAULT 0, stream INTEGER DEFAULT 0,"
                " error TEXT DEFAULT '', upstream_model TEXT DEFAULT '',"
                " req_body TEXT DEFAULT '', resp_body TEXT DEFAULT '',"
                " req_len INTEGER DEFAULT 0, resp_len INTEGER DEFAULT 0,"
                " finished INTEGER DEFAULT 1);"
                "INSERT INTO requests_new (ts,node_id,node_name,model,status,prompt_tokens,"
                " completion_tokens,stream,error,upstream_model,req_body,resp_body,"
                " req_len,resp_len,finished)"
                " SELECT ts,node_id,node_name,model,status,prompt_tokens,"
                "  completion_tokens,stream,error,"
                "  COALESCE(upstream_model,''),COALESCE(req_body,''),COALESCE(resp_body,''),"
                "  COALESCE(req_len,0),COALESCE(resp_len,0),COALESCE(finished,1) FROM requests;"
                "DROP TABLE requests;"
                "ALTER TABLE requests_new RENAME TO requests;"
                "COMMIT;"
                "PRAGMA foreign_keys=on;"
                // DROP TABLE removed the indexes; recreate them (idempotent).
                "CREATE INDEX IF NOT EXISTS idx_requests_ts ON requests(ts DESC);"
                "CREATE INDEX IF NOT EXISTS idx_requests_node ON requests(node_id);"
                "CREATE INDEX IF NOT EXISTS idx_requests_meta ON requests("
                " ts DESC, id, node_id, node_name, model, status, prompt_tokens,"
                " completion_tokens, stream, error, upstream_model, finished, req_len, resp_len);";
            char* errmsg = nullptr;
            if (sqlite3_exec(db_, rebuild, nullptr, nullptr, &errmsg) != SQLITE_OK) {
                fprintf(stderr, "[db] migrate requests rebuild: %s\n", errmsg ? errmsg : "?");
                sqlite3_free(errmsg);
            } else {
                fprintf(stderr, "[db] migrated requests: added primary key\n");
            }
        }
    }
}

Db::~Db() { if (db_) sqlite3_close(db_); }

void Db::upsertNode(Node& n) {
    std::lock_guard<std::mutex> lk(mu_);
    if (n.id > 0) {        sqlite3_stmt* st;
        sqlite3_prepare_v2(db_, "UPDATE nodes SET name=?, base_url=?, api_key=?, extra_headers=?, priority=?, enabled=?, protocol=? WHERE id=?", -1, &st, nullptr);
        sqlite3_bind_text(st, 1, n.name.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 2, n.baseUrl.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 3, n.apiKey.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 4, n.extraHeaders.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(st, 5, n.priority);
        sqlite3_bind_int(st, 6, n.enabled ? 1 : 0);
        sqlite3_bind_text(st, 7, n.protocol.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(st, 8, n.id);
        sqlite3_step(st);
        sqlite3_finalize(st);
    } else {
        sqlite3_stmt* st;
        const char* insql = "INSERT INTO nodes (name, base_url, api_key, extra_headers, priority, enabled, protocol) VALUES (?,?,?,?,?,?,?)";
        sqlite3_prepare_v2(db_, insql, -1, &st, nullptr);
        sqlite3_bind_text(st, 1, n.name.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 2, n.baseUrl.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 3, n.apiKey.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 4, n.extraHeaders.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(st, 5, n.priority);
        sqlite3_bind_int(st, 6, n.enabled ? 1 : 0);
        sqlite3_bind_text(st, 7, n.protocol.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_step(st);
        sqlite3_finalize(st);
        n.id = (int)sqlite3_last_insert_rowid(db_);
    }
}
std::vector<Node> Db::listNodes() const {
    std::lock_guard<std::mutex> lk(mu_);
    sqlite3_stmt* st;
    std::vector<Node> out;
    sqlite3_prepare_v2(db_, "SELECT id,name,base_url,api_key,extra_headers,priority,enabled,"
                            "COALESCE(protocol,'openai') FROM nodes ORDER BY priority", -1, &st, nullptr);
    while (sqlite3_step(st) == SQLITE_ROW) {
        Node n;
        n.id = sqlite3_column_int(st, 0);
        n.name = colStr(st, 1);
        n.baseUrl = colStr(st, 2);
        n.apiKey = colStr(st, 3);
        n.extraHeaders = colStr(st, 4);
        n.priority = sqlite3_column_int(st, 5);
        n.enabled = sqlite3_column_int(st, 6) != 0;
        const unsigned char* proto = sqlite3_column_text(st, 7);
        n.protocol = (proto && *proto) ? (const char*)proto : "openai";
        out.push_back(n);
    }
    sqlite3_finalize(st);
    return out;
}

void Db::removeNode(int id) {
    std::lock_guard<std::mutex> lk(mu_);
    sqlite3_stmt* st;
    sqlite3_prepare_v2(db_, "DELETE FROM nodes WHERE id=?", -1, &st, nullptr);
    sqlite3_bind_int(st, 1, id);
    sqlite3_step(st);
    sqlite3_finalize(st);
}

int64_t Db::logRequest(const RequestLog& r) {
    std::lock_guard<std::mutex> lk(mu_);
    sqlite3_stmt* st;
    sqlite3_prepare_v2(db_,
        "INSERT INTO requests (ts,node_id,node_name,model,status,prompt_tokens,completion_tokens,stream,error,upstream_model,req_body,resp_body,finished,req_len,resp_len) "
        "VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)", -1, &st, nullptr);
    sqlite3_bind_int64(st, 1, r.ts);
    sqlite3_bind_int(st, 2, r.nodeId);
    sqlite3_bind_text(st, 3, r.nodeName.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 4, r.model.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(st, 5, r.status);
    sqlite3_bind_int(st, 6, r.promptTokens);
    sqlite3_bind_int(st, 7, r.completionTokens);
    sqlite3_bind_int(st, 8, r.stream ? 1 : 0);
    sqlite3_bind_text(st, 9, r.error.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 10, r.upstreamModel.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 11, r.reqBody.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 12, r.respBody.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(st, 13, r.finished ? 1 : 0);
    sqlite3_bind_int64(st, 14, (int64_t)r.reqBody.size());
    sqlite3_bind_int64(st, 15, (int64_t)r.respBody.size());
    sqlite3_step(st);
    sqlite3_finalize(st);
    return (int64_t)sqlite3_last_insert_rowid(db_);
}

void Db::updateRequest(const RequestLog& r) {
    if (r.id <= 0) return;
    std::lock_guard<std::mutex> lk(mu_);
    sqlite3_stmt* st;
    sqlite3_prepare_v2(db_,
        "UPDATE requests SET status=?, prompt_tokens=?, completion_tokens=?, error=?, "
        "upstream_model=?, resp_body=?, resp_len=?, finished=1 WHERE id=?", -1, &st, nullptr);
    sqlite3_bind_int(st, 1, r.status);
    sqlite3_bind_int(st, 2, r.promptTokens);
    sqlite3_bind_int(st, 3, r.completionTokens);
    sqlite3_bind_text(st, 4, r.error.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 5, r.upstreamModel.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 6, r.respBody.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(st, 7, (int64_t)r.respBody.size());
    sqlite3_bind_int64(st, 8, r.id);
    sqlite3_step(st);
    sqlite3_finalize(st);
}

std::vector<RequestLog> Db::recentLogs(int limit) const {
    std::lock_guard<std::mutex> lk(mu_);
    sqlite3_stmt* st;
    sqlite3_prepare_v2(db_,
        "SELECT id,ts,node_id,node_name,model,status,prompt_tokens,completion_tokens,stream,error,"
        "COALESCE(upstream_model,''),COALESCE(req_body,''),COALESCE(resp_body,''),COALESCE(finished,1) "
        "FROM requests ORDER BY ts DESC LIMIT ?", -1, &st, nullptr);
    sqlite3_bind_int(st, 1, limit);
    std::vector<RequestLog> out;
    while (sqlite3_step(st) == SQLITE_ROW) {
        RequestLog r;
        r.id = sqlite3_column_int64(st, 0);
        r.ts = sqlite3_column_int64(st, 1);
        r.nodeId = sqlite3_column_int(st, 2);
        r.nodeName = colStr(st, 3);
        r.model = colStr(st, 4);
        r.status = sqlite3_column_int(st, 5);
        r.promptTokens = sqlite3_column_int(st, 6);
        r.completionTokens = sqlite3_column_int(st, 7);
        r.stream = sqlite3_column_int(st, 8) != 0;
        r.error = colStr(st, 9);
        r.upstreamModel = colStr(st, 10);
        r.reqBody = colStr(st, 11);
        r.respBody = colStr(st, 12);
        r.finished = sqlite3_column_int(st, 13) != 0;
        out.push_back(r);
    }
    sqlite3_finalize(st);
    return out;
}

std::vector<RequestLog> Db::recentLogMeta(int limit) const {
    std::lock_guard<std::mutex> lk(mu_);
    sqlite3_stmt* st;
    // Deliberately omits req_body/resp_body: this is polled once a second and
    // those columns can be hundreds of KB per row. The sizes come from the
    // precomputed req_len/resp_len columns — length(body) here would force
    // SQLite to read every body in full (>1s per tick on a large log).
    sqlite3_prepare_v2(db_,
        "SELECT id,ts,node_id,node_name,model,status,prompt_tokens,completion_tokens,stream,error,"
        "COALESCE(upstream_model,''),COALESCE(finished,1),"
        "COALESCE(req_len,0),COALESCE(resp_len,0) "
        "FROM requests ORDER BY ts DESC LIMIT ?", -1, &st, nullptr);
    sqlite3_bind_int(st, 1, limit);
    std::vector<RequestLog> out;
    while (sqlite3_step(st) == SQLITE_ROW) {
        RequestLog r;
        r.id = sqlite3_column_int64(st, 0);
        r.ts = sqlite3_column_int64(st, 1);
        r.nodeId = sqlite3_column_int(st, 2);
        r.nodeName = colStr(st, 3);
        r.model = colStr(st, 4);
        r.status = sqlite3_column_int(st, 5);
        r.promptTokens = sqlite3_column_int(st, 6);
        r.completionTokens = sqlite3_column_int(st, 7);
        r.stream = sqlite3_column_int(st, 8) != 0;
        r.error = colStr(st, 9);
        r.upstreamModel = colStr(st, 10);
        r.finished = sqlite3_column_int(st, 11) != 0;
        r.reqBodyLen = sqlite3_column_int64(st, 12);
        r.respBodyLen = sqlite3_column_int64(st, 13);
        out.push_back(r);
    }
    sqlite3_finalize(st);
    return out;
}

RequestLog Db::requestById(int64_t id) const {
    std::lock_guard<std::mutex> lk(mu_);
    RequestLog r;
    sqlite3_stmt* st;
    sqlite3_prepare_v2(db_,
        "SELECT id,ts,node_id,node_name,model,status,prompt_tokens,completion_tokens,stream,error,"
        "COALESCE(upstream_model,''),COALESCE(req_body,''),COALESCE(resp_body,''),COALESCE(finished,1) "
        "FROM requests WHERE id=?", -1, &st, nullptr);
    sqlite3_bind_int64(st, 1, id);
    if (sqlite3_step(st) == SQLITE_ROW) {
        r.id = sqlite3_column_int64(st, 0);
        r.ts = sqlite3_column_int64(st, 1);
        r.nodeId = sqlite3_column_int(st, 2);
        r.nodeName = colStr(st, 3);
        r.model = colStr(st, 4);
        r.status = sqlite3_column_int(st, 5);
        r.promptTokens = sqlite3_column_int(st, 6);
        r.completionTokens = sqlite3_column_int(st, 7);
        r.stream = sqlite3_column_int(st, 8) != 0;
        r.error = colStr(st, 9);
        r.upstreamModel = colStr(st, 10);
        r.reqBody = colStr(st, 11);
        r.respBody = colStr(st, 12);
        r.finished = sqlite3_column_int(st, 13) != 0;
        r.reqBodyLen = (int64_t)r.reqBody.size();
        r.respBodyLen = (int64_t)r.respBody.size();
    }
    sqlite3_finalize(st);
    return r;
}

void Db::removeRequest(int64_t id) {
    if (id <= 0) return;
    std::lock_guard<std::mutex> lk(mu_);
    sqlite3_stmt* st;
    sqlite3_prepare_v2(db_, "DELETE FROM requests WHERE id=?", -1, &st, nullptr);
    sqlite3_bind_int64(st, 1, id);
    sqlite3_step(st);
    sqlite3_finalize(st);
}

void Db::clearRequests() {
    std::lock_guard<std::mutex> lk(mu_);
    sqlite3_exec(db_, "DELETE FROM requests", nullptr, nullptr, nullptr);
}

std::vector<NodeStat> Db::nodeStats() const {
    std::lock_guard<std::mutex> lk(mu_);
    sqlite3_stmt* st;
    sqlite3_prepare_v2(db_,
        "SELECT node_id, SUM(prompt_tokens), SUM(completion_tokens), COUNT(*), MAX(ts) "
        "FROM requests WHERE node_id > 0 GROUP BY node_id", -1, &st, nullptr);
    std::vector<NodeStat> out;
    while (sqlite3_step(st) == SQLITE_ROW) {
        NodeStat ns;
        ns.nodeId = sqlite3_column_int(st, 0);
        ns.promptTokens = sqlite3_column_int64(st, 1);
        ns.completionTokens = sqlite3_column_int64(st, 2);
        ns.requests = sqlite3_column_int(st, 3);
        ns.lastUsedMs = sqlite3_column_int64(st, 4);
        out.push_back(ns);
    }
    sqlite3_finalize(st);
    return out;
}

std::vector<ModelStat> Db::modelStats() const {
    std::lock_guard<std::mutex> lk(mu_);
    sqlite3_stmt* st;
    sqlite3_prepare_v2(db_, "SELECT model, SUM(prompt_tokens), SUM(completion_tokens), COUNT(*), SUM(CASE WHEN status=200 THEN 1 ELSE 0 END), MAX(ts) FROM requests GROUP BY model ORDER BY MAX(ts) DESC", -1, &st, nullptr);
    std::vector<ModelStat> out;
    while (sqlite3_step(st) == SQLITE_ROW) {
        ModelStat ms;
        ms.model = colStr(st, 0);
        ms.promptTokens = sqlite3_column_int64(st, 1);
        ms.completionTokens = sqlite3_column_int64(st, 2);
        ms.requests = sqlite3_column_int(st, 3);
        ms.okRequests = sqlite3_column_int(st, 4);
        ms.lastUsedMs = sqlite3_column_int64(st, 5);
        out.push_back(ms);
    }
    sqlite3_finalize(st);
    return out;
}

void Db::pruneLogs(int keepDays) {
    std::lock_guard<std::mutex> lk(mu_);
    int64_t cutoff = NowMs() - (int64_t)keepDays * 86400000;
    sqlite3_stmt* st;
    sqlite3_prepare_v2(db_, "DELETE FROM requests WHERE ts < ?", -1, &st, nullptr);
    sqlite3_bind_int64(st, 1, cutoff);
    sqlite3_step(st);
    sqlite3_finalize(st);
}

std::string Db::getSetting(const std::string& key, const std::string& def) const {
    std::lock_guard<std::mutex> lk(mu_);
    sqlite3_stmt* st;
    std::string out = def;
    sqlite3_prepare_v2(db_, "SELECT v FROM settings WHERE k=?", -1, &st, nullptr);
    sqlite3_bind_text(st, 1, key.c_str(), -1, SQLITE_TRANSIENT);
    if (sqlite3_step(st) == SQLITE_ROW) {
        const unsigned char* p = sqlite3_column_text(st, 0);
        out = p ? (const char*)p : "";
    }
    sqlite3_finalize(st);
    return out;
}

void Db::setSetting(const std::string& key, const std::string& value) {
    std::lock_guard<std::mutex> lk(mu_);
    sqlite3_stmt* st;
    sqlite3_prepare_v2(db_, "INSERT INTO settings (k,v) VALUES (?,?) ON CONFLICT(k) DO UPDATE SET v=excluded.v", -1, &st, nullptr);
    sqlite3_bind_text(st, 1, key.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 2, value.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_step(st);
    sqlite3_finalize(st);
}

























