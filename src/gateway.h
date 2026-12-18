#pragma once
#include <string>
#include <vector>
#include <functional>
#include <atomic>
#include <mutex>
#include <memory>
#include <thread>
#include <set>
#include <map>

#include "njson.hpp"
#include <httplib.h>
#include "db.h"

struct Settings {
    int port = 8787;
    std::string bindAddr = "0.0.0.0";
    std::string authKey;            // Bearer key required by clients (empty = no auth)
    int retriesPerNode = 2;         // same-node retry count on failure
    int cooldownMs = 5 * 60 * 1000; // node cooldown after exhausting retries
    int connectTimeoutSec = 5;
    int firstByteTimeoutSec = 30;
    int logKeepDays = 30;
};

// Parsed form of a node base URL. httplib::Client(scheme_host_port) anchors its
// regex and rejects a URL carrying a path, so the parts are split out here.
struct UrlParts {
    std::string scheme = "http";
    std::string host = "127.0.0.1";
    int port = 80;
    std::string basePath;   // e.g. "/v1", no trailing slash
};

UrlParts splitUrl(const std::string& url);

// Builds a plain or TLS client depending on the URL scheme. Callers must not
// construct httplib::Client directly for a https:// URL: it would speak plain
// HTTP to the TLS port ("The plain HTTP request was sent to HTTPS port").
std::unique_ptr<httplib::ClientImpl> makeClient(const UrlParts& up);

// ── file logging ───────────────────────────────────────────────────────────
// A WIN32 target has no stdout/stderr, and this machine's Windows Error
// Reporting is disabled (no WER events, no CrashDumps), so silent exits left
// no trace at all. LogFile keeps a rotating plain-text log next to gateway.db
// (%APPDATA%\MultiNodeGateway\gateway.log, gateway.log.1..gateway.log.4) that
// records the startup banner, service start/stop, node reloads, every request
// and every uncaught exception. Call logLine() from anywhere; it is thread-safe.
class LogFile {
public:
    explicit LogFile(const std::string& path);
    ~LogFile();
    void write(const std::string& line);
private:
    void rotateIfNeeded();
    std::mutex mu_;
    std::string path_;
    HANDLE file_ = INVALID_HANDLE_VALUE;
    int64_t size_ = 0;
};
void glogInit(const std::string& dir);
void glog(const std::string& line);

class Gateway {
public:
    explicit Gateway(std::shared_ptr<Db> db);
    ~Gateway();

    bool start();
    void stop();
    bool running() const { return running_.load(); }
    std::string lastError() const { return lastError_; }

    Settings settings() const { std::lock_guard<std::mutex> lk(cfgMu_); return cfg_; }
    void updateSettings(const Settings& s);

    void reloadNodes();
    std::vector<Node> nodes();

    // Node runtime status for the GUI: id -> "(cooldown Ns)" description, empty if healthy
    std::map<int, std::string> nodeStatus();

    // Live counters for streams that are still in flight, keyed by log row id.
    // The DB row only receives tokens when the stream ends, so without this the
    // UI could not show progress in real time.
    struct LiveStream {
        int64_t rowId = 0;
        int nodeId = 0;
        std::string nodeName;
        std::string model;          // upstream model actually in use
        int64_t bytes = 0;          // raw upstream bytes so far
        int64_t textChars = 0;      // produced text characters so far
        int64_t startedMs = 0;
    };
    std::vector<LiveStream> activeStreams() const;

    std::vector<ModelStat> modelStats() const { return db_->modelStats(); }
    std::vector<NodeStat> nodeStats() const { return db_->nodeStats(); }
    std::vector<RequestLog> recentLogs(int limit) const { return db_->recentLogs(limit); }

private:
    struct NodeState {
        Node node;
        std::atomic<int64_t> failUntil{0};
        std::atomic<int> consecutiveFails{0};
        std::atomic<int64_t> lastUsedMs{0};
        std::atomic<uint64_t> streamSeq{0};   // staggers stream probes to the same node
        explicit NodeState(const Node& n) : node(n) {}
        bool available(int64_t now) const { return node.enabled && failUntil.load() <= now; }
    };

    void handleChat(const std::string& body, httplib::Response& res);
    // OpenAI Responses API (/v1/responses). Upstreams that implement it get a
    // straight passthrough; the routing/retry/cooldown/logging rules are shared
    // with handleChat.
    void handleResponses(const std::string& body, httplib::Response& res);
    // Anthropic Messages API (/v1/messages).
    void handleMessages(const std::string& body, httplib::Response& res);
    // Shared implementation: routes `body` to a node and forwards it to the
    // node's endpoint for `logicalApi` ("/chat/completions", "/responses" or
    // "/messages"). The node's protocol decides the real upstream path; when
    // client dialect and node protocol differ (messages <-> chat/completions)
    // the request AND response are converted on the fly (streaming included).
    // "/responses" stays passthrough.
    void handleCompletion(const std::string& body, httplib::Response& res,
                          const std::string& logicalApi);
    void handleModels(httplib::Response& res);

    // Shared state for the streaming content provider / releaser pair. Both run
    // after the handler returns, so they must not capture locals by reference.
    struct StreamState {
        // Cap on the streamed response text kept for the log detail view; a long
        // generation should not bloat the database.
        static const size_t kRespCap = 256 * 1024;
        std::shared_ptr<std::string> err = std::make_shared<std::string>();
        std::string resp;            // upstream SSE text, capped at kRespCap
        int promptTok = 0;
        int complTok = 0;
        // httplib calls the chunked provider repeatedly; this makes it run the
        // upstream stream exactly once and then end the response.
        bool done = false;
        // Live progress, updated as chunks arrive so the UI can show tokens
        // while the stream is still running.
        int64_t rowId = 0;
        std::atomic<int64_t> bytes{0};
        std::atomic<int64_t> textChars{0};   // characters of produced text
        // Guards `done` plus the provider's write cursor: the upstream reader
        // thread (forwardToNode's ContentReceiver) and the httplib writer loop
        // run concurrently — without this they raced on done/resp and could
        // double-write or corrupt the shared strings.
        std::mutex mu;
    };

    // One attempt against one node, forwarding to the node's endpoint for
    // `logicalApi`. If `sink` is non-null the upstream body is streamed straight
    // through it. Returns the upstream status code, or 0 for a transport error.
    // With `probeOnly` the call stops as soon as the status line is read, so it
    // costs one round trip instead of a full generation. `progress`/`textChars`
    // receive live byte / produced-text counters while streaming.
    int forwardToNode(NodeState& ns, const json& req, const std::string& logicalApi,
                      bool stream,
                      httplib::DataSink* sink,
                      std::string* err, int* promptTok, int* complTok,
                      bool probeOnly = false,
                      std::atomic<int64_t>* progress = nullptr,
                      std::atomic<int64_t>* textChars = nullptr);

    void markFailed(NodeState& ns, bool hardFail);
    void pruneLoop();

    std::shared_ptr<Db> db_;
    mutable std::mutex cfgMu_;
    Settings cfg_;
    // shared_ptr, not raw pointers: reloadNodes() (GUI add/edit/enable-toggle)
    // replaces the vector while a stream may still be in flight, and the
    // chunked provider holds onto its node for minutes afterwards.
    std::vector<std::shared_ptr<NodeState>> nodes_;
    std::mutex nodesMu_;
    // Streams currently in flight, guarded by liveMu_. The StreamState pointer
    // lets activeStreams() read the atomics without holding the lock.
    struct LiveEntry {
        LiveStream info;
        std::shared_ptr<StreamState> state;
    };
    mutable std::mutex liveMu_;
    std::map<int64_t, LiveEntry> live_;
    std::unique_ptr<httplib::Server> server_;
    std::thread worker_;
    std::atomic<bool> running_{false};
    std::string lastError_;
    // In-flight stream count. stop() waits (bounded) for streams to finish so a
    // restart cannot destroy the Gateway out from under a running provider.
    std::atomic<int> inFlight_{0};
};
