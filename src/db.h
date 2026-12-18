#pragma once
#include <string>
#include <vector>
#include <atomic>
#include <sqlite3.h>
#include <mutex>

struct Node {
    int id = 0;
    std::string name;
    std::string baseUrl;
    std::string apiKey;
    std::string extraHeaders;
    int priority = 100;
    bool enabled = true;
    // Wire protocol the upstream speaks: "openai" (chat/completions or
    // responses) or "anthropic" (/v1/messages with x-api-key). Decides both the
    // path appended to baseUrl and the auth headers.
    std::string protocol = "openai";
};

struct ModelMapping {
    int id = 0;
    std::string publicName;
    int nodeId = 0;
    std::string upstreamModel;
};

struct RequestLog {
    int64_t id = 0;             // row id (0 until inserted); used to update in place
    int64_t ts = 0;
    int nodeId = 0;
    std::string nodeName;
    std::string model;          // what the client asked for (informational only)
    std::string upstreamModel;  // what was actually forwarded upstream
    int status = 0;
    int promptTokens = 0;
    int completionTokens = 0;
    bool stream = false;
    bool finished = true;       // false while a stream is still in flight
    std::string error;
    std::string reqBody;        // full forwarded request body
    std::string respBody;       // upstream response (may be truncated for streams)
    // Sizes when only metadata was loaded (bodies deliberately not fetched).
    int64_t reqBodyLen = 0;
    int64_t respBodyLen = 0;
};

struct ModelStat {
    std::string model;
    long long promptTokens = 0;
    long long completionTokens = 0;
    int requests = 0;
    int okRequests = 0;
    int64_t lastUsedMs = 0;
};

// Per-node rollup shown in the node table.
struct NodeStat {
    int nodeId = 0;
    long long promptTokens = 0;
    long long completionTokens = 0;
    int requests = 0;
    int64_t lastUsedMs = 0;     // wall-clock ms of the last request
};

class Db {
public:
    explicit Db(const std::string& path);
    ~Db();

    void upsertNode(Node& n);
    std::vector<Node> listNodes() const;
    void removeNode(int id);

    void upsertModelMap(const ModelMapping& m);
    std::vector<ModelMapping> listModelMaps() const;
    void removeModelMap(int id);
    ModelMapping findModelMap(const std::string& publicName) const;

    // Inserts the row and returns its id, so a streaming request can be shown in
    // the UI immediately and finalised later with updateRequest().
    int64_t logRequest(const RequestLog& r);
    // Updates an existing row (tokens/status/bodies once a stream completes).
    void updateRequest(const RequestLog& r);
    std::vector<RequestLog> recentLogs(int limit) const;
    // Metadata only (no req_body/resp_body). The UI table polls this every
    // second; loading the bodies there would move tens of MB per second and
    // crashed Qt. Bodies are fetched on demand by requestById().
    std::vector<RequestLog> recentLogMeta(int limit) const;
    // Full row including bodies, for the detail viewer. Returns id=0 if absent.
    RequestLog requestById(int64_t id) const;
    void removeRequest(int64_t id);
    void clearRequests();
    std::vector<ModelStat> modelStats() const;
    std::vector<NodeStat> nodeStats() const;
    void pruneLogs(int keepDays);

    // key/value settings persistence
    std::string getSetting(const std::string& key, const std::string& def = "") const;
    void setSetting(const std::string& key, const std::string& value);

private:
    void migrate();

    mutable std::mutex mu_;
    sqlite3* db_ = nullptr;
};

std::string DbDir();
int64_t NowMs();
