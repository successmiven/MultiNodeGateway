#include "gateway.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <algorithm>
#include <cstdio>
#include <cstdarg>

// ── file logging ───────────────────────────────────────────────────────────
// The exe has no console, WER is disabled on this machine, so a crash used to
// leave no trace. Every interesting event goes to gateway.log next to the DB.
namespace {
LogFile* g_log = nullptr;
std::mutex g_logMu;
}

void glogInit(const std::string& dir) {
    std::lock_guard<std::mutex> lk(g_logMu);
    g_log = new LogFile(dir + "/gateway.log");
    char host[MAX_COMPUTERNAME_LENGTH + 1] = {};
    DWORD hostLen = sizeof(host);
    GetComputerNameA(host, &hostLen);
    g_log->write("==== MultiNodeGateway v1.0.3 pid=" + std::to_string(GetCurrentProcessId()) +
                 " started " + std::to_string(NowMs()) + " ====");
}

void glog(const std::string& line) {
    LogFile* f;
    { std::lock_guard<std::mutex> lk(g_logMu); f = g_log; }
    if (f) f->write(line);
}

LogFile::LogFile(const std::string& path) : path_(path) {
    rotateIfNeeded();
    file_ = CreateFileA(path_.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ, nullptr,
                        OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file_ != INVALID_HANDLE_VALUE) {
        LARGE_INTEGER sz{};
        GetFileSizeEx(file_, &sz);
        size_ = (int64_t)sz.QuadPart;
    }
}

LogFile::~LogFile() {
    if (file_ != INVALID_HANDLE_VALUE) CloseHandle(file_);
}

void LogFile::rotateIfNeeded() {
    // Rotate at 5 MB, keeping four generations: gateway.log, .1 ... .4.
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExA(path_.c_str(), GetFileExInfoStandard, &fad)) return;
    LARGE_INTEGER sz{};
    sz.LowPart = fad.nFileSizeLow;
    sz.HighPart = fad.nFileSizeHigh;
    if (sz.QuadPart < 5 * 1024 * 1024) return;
    for (int i = 3; i >= 1; --i) {
        std::string src = path_ + "." + std::to_string(i);
        std::string dst = path_ + "." + std::to_string(i + 1);
        DeleteFileA(dst.c_str());
        MoveFileExA(src.c_str(), dst.c_str(), MOVEFILE_REPLACE_EXISTING);
    }
    DeleteFileA((path_ + ".1").c_str());
    MoveFileExA(path_.c_str(), (path_ + ".1").c_str(), MOVEFILE_REPLACE_EXISTING);
}

void LogFile::write(const std::string& line) {
    std::lock_guard<std::mutex> lk(mu_);
    if (file_ == INVALID_HANDLE_VALUE) {
        // First write after construction failed (locked file?): retry lazily.
        file_ = CreateFileA(path_.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ, nullptr,
                            OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file_ == INVALID_HANDLE_VALUE) return;
    }
    SYSTEMTIME st{};
    GetLocalTime(&st);
    char ts[32];
    sprintf_s(ts, "%04d-%02d-%02d %02d:%02d:%02d.%03d ", st.wYear, st.wMonth, st.wDay,
              st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    std::string out(ts);
    out += line;
    out += "\r\n";
    DWORD written = 0;
    WriteFile(file_, out.data(), (DWORD)out.size(), &written, nullptr);
    size_ += written;
    if (size_ > 5 * 1024 * 1024) {
        CloseHandle(file_);
        file_ = INVALID_HANDLE_VALUE;
        size_ = 0;
        rotateIfNeeded();
        file_ = CreateFileA(path_.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ, nullptr,
                            OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    }
}

Gateway::Gateway(std::shared_ptr<Db> db) : db_(std::move(db)) {}

Gateway::~Gateway() { stop(); }

void Gateway::updateSettings(const Settings& s) {
    std::lock_guard<std::mutex> lk(cfgMu_);
    cfg_ = s;
}

void Gateway::reloadNodes() {
    auto list = db_->listNodes();
    std::lock_guard<std::mutex> lk(nodesMu_);
    // Dropping the vector only releases the gateway's references; any stream
    // still in flight holds its own shared_ptr and stays safe.
    nodes_.clear();
    for (auto& n : list) nodes_.push_back(std::make_shared<NodeState>(n));
    glog("reloadNodes: " + std::to_string(list.size()) + " nodes loaded");
}

std::vector<Node> Gateway::nodes() {
    std::lock_guard<std::mutex> lk(nodesMu_);
    std::vector<Node> out;
    for (auto& p : nodes_) out.push_back(p->node);
    return out;
}

std::map<int, std::string> Gateway::nodeStatus() {
    std::lock_guard<std::mutex> lk(nodesMu_);
    std::map<int, std::string> out;
    int64_t now = NowMs();
    for (auto& p : nodes_) {
        if (!p->node.enabled) { out[p->node.id] = "\u5DF2\u7981\u7528"; continue; }
        int64_t until = p->failUntil.load();
        if (until > now) out[p->node.id] = "\u51B7\u5374 " + std::to_string((until - now) / 1000 + 1) + "s";
        else out[p->node.id] = "";
    }
    return out;
}

std::vector<Gateway::LiveStream> Gateway::activeStreams() const {
    std::lock_guard<std::mutex> lk(liveMu_);
    std::vector<LiveStream> out;
    out.reserve(live_.size());
    for (auto& kv : live_) {
        LiveStream ls = kv.second.info;
        if (kv.second.state) {
            ls.bytes = kv.second.state->bytes.load();
            ls.textChars = kv.second.state->textChars.load();
        }
        out.push_back(ls);
    }
    return out;
}

bool Gateway::start() {
    if (running_.load()) return true;
    reloadNodes();
    lastError_.clear();
    server_ = std::make_unique<httplib::Server>();
    server_->set_read_timeout(300, 0);
    server_->set_write_timeout(300, 0);
    server_->set_payload_max_length(64ull * 1024 * 1024);
    // httplib guards routing() with try/catch, but the response body (chunked
    // provider + releaser) is written AFTER that try/catch returns, so an
    // exception thrown there would escape into the worker thread and silently
    // terminate the process. The exception handler also fires for those paths
    // when set (httplib re-checks it); register one to log and 500 instead.
    server_->set_exception_handler([](const httplib::Request& req, httplib::Response& res,
                                      std::exception_ptr ep) {
        std::string what = "unknown";
        try { std::rethrow_exception(ep); }
        catch (const std::exception& e) { what = e.what(); }
        catch (...) {}
        glog(std::string("EXCEPTION in handler ") + req.method + " " + req.path + ": " + what);
        res.status = 500;
        res.set_content("{\"error\":{\"message\":\"internal exception: " + what + "\"}}",
                        "application/json");
    });
    server_->set_pre_routing_handler([this](const httplib::Request& req, httplib::Response& res) -> httplib::Server::HandlerResponse {
        std::string key;
        { std::lock_guard<std::mutex> lk(cfgMu_); key = cfg_.authKey; }
        if (key.empty()) return httplib::Server::HandlerResponse::Unhandled;
        std::string auth = req.get_header_value("Authorization");
        if (auth.rfind("Bearer ", 0) == 0 && auth.substr(7) == key) return httplib::Server::HandlerResponse::Unhandled;
        res.status = 401;
        res.set_content("{\"error\":{\"message\":\"unauthorized\"}}", "application/json");
        return httplib::Server::HandlerResponse::Handled;
    });
    server_->Post("/v1/chat/completions", [this](const httplib::Request& req, httplib::Response& res) { handleChat(req.body, res); });
    server_->Post("/v1/responses", [this](const httplib::Request& req, httplib::Response& res) { handleResponses(req.body, res); });
    server_->Post("/v1/messages", [this](const httplib::Request& req, httplib::Response& res) { handleMessages(req.body, res); });
    server_->Get("/v1/models", [this](const httplib::Request&, httplib::Response& res) { handleModels(res); });
    server_->Get("/", [](const httplib::Request&, httplib::Response& res) {
        res.set_content("MultiNode Gateway running.\n"
                        "POST /v1/chat/completions   (OpenAI)\n"
                        "POST /v1/responses          (OpenAI Responses)\n"
                        "POST /v1/messages           (Anthropic)\n"
                        "GET  /v1/models", "text/plain");
    });
    std::string addr; int port;
    { std::lock_guard<std::mutex> lk(cfgMu_); addr = cfg_.bindAddr; port = cfg_.port; }
    glog("start: listening on " + addr + ":" + std::to_string(port));
    worker_ = std::thread([this, addr, port]() {
        bool ok = server_->listen(addr, port);
        if (!ok) {
            lastError_ = "bind failed (" + addr + ":" + std::to_string(port) + ")";
            glog("start: " + lastError_);
            running_.store(false);
            return;
        }
        pruneLoop();
    });
    server_->wait_until_ready();
    if (!lastError_.empty()) {
        if (worker_.joinable()) worker_.join();
        return false;
    }
    running_.store(true);
    return true;
}

void Gateway::stop() {
    if (server_) server_->stop();
    running_.store(false);
    if (worker_.joinable()) worker_.join();
    // Give streams in flight a moment to finish before the server (and with it
    // the worker threads running their providers) goes away. Without this a
    // restart while streaming can destroy the Gateway while a provider still
    // dereferences `this` (heap crash inside a worker thread).
    for (int i = 0; i < 50 && inFlight_.load() > 0; ++i) Sleep(100);
    if (inFlight_.load() > 0)
        glog("stop: " + std::to_string(inFlight_.load()) + " stream(s) still active");
    server_.reset();
}

void Gateway::markFailed(NodeState& ns, bool hardFail) {
    std::lock_guard<std::mutex> lk(cfgMu_);
    if (hardFail) {
        // A 4xx (bad request / bad key) will not fix itself by retrying; apply a
        // short cooldown so the node is skipped for a while but can come back.
        ns.failUntil.store(NowMs() + std::min<int64_t>(cfg_.cooldownMs, 60 * 1000));
        ns.consecutiveFails.store(0);
        return;
    }
    int fails = ns.consecutiveFails.fetch_add(1) + 1;
    // Only cool the node down once the per-node retry budget is exhausted.
    if (fails >= std::max(1, cfg_.retriesPerNode + 1)) {
        ns.failUntil.store(NowMs() + cfg_.cooldownMs);
        ns.consecutiveFails.store(0);
    }
}

void Gateway::pruneLoop() {
    while (running_.load()) {
        { std::lock_guard<std::mutex> lk(cfgMu_); db_->pruneLogs(cfg_.logKeepDays); }
        for (int i = 0; i < 60 && running_.load(); ++i) Sleep(1000);
    }
}

void Gateway::handleModels(httplib::Response& res) {
    // Only expose mapped public names. Never contact upstreams here: it is slow
    // and it would leak the real upstream model ids to the client.
    // Models bound to a disabled node are filtered out: they would otherwise
    // show up in clients' model lists (e.g. Claude's picker) while requests
    // using them silently route to whatever node happens to be enabled.
    std::set<int> enabledNodes;
    for (auto& n : db_->listNodes())
        if (n.enabled) enabledNodes.insert(n.id);
    json data = json::array();
    auto maps = db_->listModelMaps();
    std::set<std::string> emitted;
    for (auto& m : maps) {
        if (m.publicName.empty() || emitted.count(m.publicName)) continue;
        if (!enabledNodes.count(m.nodeId)) continue;
        emitted.insert(m.publicName);
        data.push_back({{"id", m.publicName}, {"object", "model"}, {"owned_by", "multinode"}});
    }
    json out = {{"object", "list"}, {"data", data}};
    res.set_content(out.dump(), "application/json");
}

namespace {

UrlParts splitUrlImpl(const std::string& url) {
    UrlParts p;
    std::string rest = url;
    auto se = rest.find("://");
    if (se != std::string::npos) {
        p.scheme = rest.substr(0, se);
        rest = rest.substr(se + 3);
    }
    auto slash = rest.find('/');
    std::string hostPort = (slash != std::string::npos) ? rest.substr(0, slash) : rest;
    if (slash != std::string::npos) p.basePath = rest.substr(slash);
    while (!p.basePath.empty() && p.basePath.back() == '/') p.basePath.pop_back();

    auto colon = hostPort.rfind(':');
    if (colon != std::string::npos) {
        p.host = hostPort.substr(0, colon);
        try { p.port = std::stoi(hostPort.substr(colon + 1)); } catch (...) {}
    } else {
        p.host = hostPort;
        p.port = (p.scheme == "https") ? 443 : 80;
    }
    if (p.host.empty()) p.host = "127.0.0.1";
    if (p.port <= 0 || p.port > 65535) p.port = (p.scheme == "https") ? 443 : 80;
    return p;
}

// Build the right client for the URL's scheme. Using httplib::Client for an
// https URL would speak plain HTTP to the TLS port and the server answers
// "The plain HTTP request was sent to HTTPS port".
//
// SSLClient derives from ClientImpl (not from Client), so return the base
// pointer: every method used below lives on ClientImpl.
std::unique_ptr<httplib::ClientImpl> makeClientImpl(const UrlParts& up) {
#ifdef CPPHTTPLIB_OPENSSL_SUPPORT
    if (up.scheme == "https") {
        auto cli = std::make_unique<httplib::SSLClient>(up.host, up.port);
        // Many private/self-hosted endpoints use certificates this machine does
        // not trust; verification would fail the request outright.
        cli->enable_server_certificate_verification(false);
        return cli;
    }
#endif
    return std::make_unique<httplib::ClientImpl>(up.host, up.port);
}

} // namespace

UrlParts splitUrl(const std::string& url) { return splitUrlImpl(url); }

std::unique_ptr<httplib::ClientImpl> makeClient(const UrlParts& up) {
    return makeClientImpl(up);
}

// Pull token counts out of either API's usage object. Chat Completions uses
// prompt_tokens/completion_tokens; the Responses API uses
// input_tokens/output_tokens.
static void readUsage(const json& j, int* promptTok, int* complTok) {
    if (!j.is_object()) return;
    // Anthropic reports usage at the top level; OpenAI nests it under "usage".
    auto take = [&](const json& u) {
        if (!u.is_object()) return;
        if (u.contains("prompt_tokens")) *promptTok = u.value("prompt_tokens", *promptTok);
        else if (u.contains("input_tokens")) *promptTok = u.value("input_tokens", *promptTok);
        if (u.contains("completion_tokens")) *complTok = u.value("completion_tokens", *complTok);
        else if (u.contains("output_tokens")) *complTok = u.value("output_tokens", *complTok);
    };
    if (j.contains("usage")) take(j["usage"]);
    // Responses API nests the object under "response"; Anthropic stream events
    // nest it under "message" (message_start) or carry it directly
    // (message_delta).
    if (j.contains("response")) take(j["response"].value("usage", json::object()));
    if (j.contains("message")) take(j["message"].value("usage", json::object()));
}

// Which upstream API path does this node expose for the requested logical API?
// A node marked "anthropic" only speaks /v1/messages, and vice versa, so the
// path is derived from the node's protocol rather than from the client's URL.
static std::string pathForNode(const Node& n, const std::string& logicalApi) {
    const bool anthropic = (n.protocol == "anthropic");
    if (anthropic) return "/messages";
    if (logicalApi == "/responses") return "/responses";
    return "/chat/completions";
}

// ── wire-format conversion (Anthropic <-> OpenAI) ──────────────────────────
// The gateway exposes three client entries; each node speaks OpenAI or
// Anthropic. Same-protocol pairs are forwarded verbatim. Cross pairs used to
// get only a path rewrite, so e.g. Claude Code on /v1/messages received an
// OpenAI-shaped body it cannot parse ("logged as 200, client sees nothing").
// These helpers convert request AND response (streaming and not) for the
// messages <-> chat/completions pair. /responses stays passthrough: only
// upstreams implementing the Responses API natively serve it.
enum class ConvDir { None, AnthropicToOpenAI, OpenAIToAnthropic };

// AnthropicToOpenAI: client speaks Anthropic, node speaks OpenAI
//   (request A->O, response O->A). OpenAIToAnthropic is the mirror image.
static ConvDir convDirFor(const Node& n, const std::string& logicalApi) {
    if (logicalApi == "/responses") return ConvDir::None;
    const bool anthropicClient = (logicalApi == "/messages");
    const bool anthropicNode = (n.protocol == "anthropic");
    if (anthropicClient == anthropicNode) return ConvDir::None;
    return anthropicClient ? ConvDir::AnthropicToOpenAI : ConvDir::OpenAIToAnthropic;
}

static std::string makeStreamId(const std::string& prefix) {
    static std::atomic<unsigned> seq{0};
    return prefix + std::to_string((unsigned long long)NowMs()) +
           "-" + std::to_string(seq.fetch_add(1));
}

// OpenAI finish_reason <-> Anthropic stop_reason.
static std::string mapFinishToAnthropic(const std::string& fr) {
    if (fr == "tool_calls" || fr == "function_call") return "tool_use";
    if (fr == "length") return "max_tokens";
    return "end_turn";
}
static std::string mapStopToOpenAI(const std::string& sr) {
    if (sr == "tool_use") return "tool_calls";
    if (sr == "max_tokens") return "length";
    return "stop";
}

// Join the text of an Anthropic content field (string or block array).
// Used for `system`, user/assistant content and tool_result payloads.
static std::string anthropicTextOf(const json& content) {
    if (content.is_string()) return content.get<std::string>();
    std::string out;
    if (content.is_array()) {
        for (const auto& b : content) {
            if (!b.is_object()) continue;
            if (b.value("type", "") == "text" && b.contains("text") && b["text"].is_string()) {
                if (!out.empty()) out += "\n";
                out += b["text"].get<std::string>();
            }
        }
    }
    return out;
}

// Anthropic /v1/messages request -> OpenAI chat/completions request.
// Anthropic-only fields (thinking, metadata, context_management,
// output_config) are dropped; unknown scalars are carried over.
static json convertReqAnthropicToOpenAI(const json& req) {
    json out;
    out["model"] = req.value("model", "");
    json msgs = json::array();

    // Top-level system: string or array of text blocks (cache_control ignored).
    if (req.contains("system")) {
        std::string sys = anthropicTextOf(req["system"]);
        if (!sys.empty()) msgs.push_back({{"role", "system"}, {"content", sys}});
    }

    if (req.contains("messages") && req["messages"].is_array()) {
        for (const auto& m : req["messages"]) {
            if (!m.is_object()) continue;
            const std::string role = m.value("role", "user");
            const json content = m.contains("content") ? m["content"] : json("");
            if (role == "system") {
                // Claude Code occasionally embeds a system-role message.
                std::string sys = anthropicTextOf(content);
                if (!sys.empty()) msgs.push_back({{"role", "system"}, {"content", sys}});
                continue;
            }
            if (content.is_string()) {
                msgs.push_back({{"role", role}, {"content", content}});
                continue;
            }
            if (!content.is_array()) continue;

            if (role == "assistant") {
                std::string text;
                json toolCalls = json::array();
                for (const auto& b : content) {
                    const std::string t = b.value("type", "");
                    if (t == "text" && b.contains("text") && b["text"].is_string()) {
                        if (!text.empty()) text += "\n";
                        text += b["text"].get<std::string>();
                    } else if (t == "tool_use") {
                        json fn;
                        fn["name"] = b.value("name", "");
                        const json input = b.value("input", json::object());
                        fn["arguments"] = input.is_null() ? std::string("{}") : input.dump();
                        json tc;
                        tc["id"] = b.value("id", "");
                        tc["type"] = "function";
                        tc["function"] = fn;
                        toolCalls.push_back(tc);
                    }
                    // thinking / redacted_thinking blocks: history only, drop.
                }
                json am;
                am["role"] = "assistant";
                if (!text.empty()) am["content"] = text;
                else if (toolCalls.empty()) am["content"] = "";
                if (!toolCalls.empty()) am["tool_calls"] = toolCalls;
                msgs.push_back(am);
            } else {
                // user: text/image blocks become one message with array
                // content; each tool_result becomes its own role:tool message.
                json parts = json::array();
                for (const auto& b : content) {
                    const std::string t = b.value("type", "");
                    if (t == "text" && b.contains("text") && b["text"].is_string()) {
                        parts.push_back({{"type", "text"}, {"text", b["text"]}});
                    } else if (t == "image" && b.contains("source") && b["source"].is_object()) {
                        const json& src = b["source"];
                        std::string url;
                        if (src.value("type", "") == "base64" &&
                            src.contains("data") && src["data"].is_string()) {
                            url = "data:" + src.value("media_type", std::string("image/png")) +
                                  ";base64," + src["data"].get<std::string>();
                        } else if (src.value("type", "") == "url" &&
                                   src.contains("url") && src["url"].is_string()) {
                            url = src["url"].get<std::string>();
                        }
                        if (!url.empty()) parts.push_back({{"type", "image_url"}, {"image_url", {{"url", url}}}});
                    }
                }
                if (!parts.empty()) msgs.push_back({{"role", "user"}, {"content", parts}});
                for (const auto& b : content) {
                    if (b.value("type", "") != "tool_result") continue;
                    json tm;
                    tm["role"] = "tool";
                    tm["tool_call_id"] = b.value("tool_use_id", "");
                    const std::string inner = anthropicTextOf(b.contains("content") ? b["content"] : json(""));
                    tm["content"] = inner.empty() ? std::string("(no output)") : inner;
                    msgs.push_back(tm);
                }
            }
        }
    }
    out["messages"] = msgs;

    // Scalars understood by both sides.
    for (const char* k : {"max_tokens", "temperature", "top_p"})
        if (req.contains(k)) out[k] = req[k];
    if (req.contains("stop_sequences") && req["stop_sequences"].is_array())
        out["stop"] = req["stop_sequences"];

    // Tools: Anthropic {name, description, input_schema} -> OpenAI function wrapper.
    if (req.contains("tools") && req["tools"].is_array() && !req["tools"].empty()) {
        json tools = json::array();
        for (const auto& t : req["tools"]) {
            if (!t.is_object()) continue;
            json fn;
            fn["name"] = t.value("name", "");
            if (t.contains("description")) fn["description"] = t["description"];
            fn["parameters"] = t.value("input_schema", json::object());
            tools.push_back({{"type", "function"}, {"function", fn}});
        }
        out["tools"] = tools;
    }
    if (req.contains("tool_choice") && req["tool_choice"].is_object()) {
        const json tc = req["tool_choice"];
        const std::string ty = tc.value("type", "auto");
        if (ty == "any") out["tool_choice"] = "required";
        else if (ty == "none") out["tool_choice"] = "none";
        else if (ty == "tool") out["tool_choice"] = {{"type", "function"}, {"function", {{"name", tc.value("name", "")}}}};
        else out["tool_choice"] = "auto";
    }
    out["stream"] = req.value("stream", false);
    return out;
}

// OpenAI chat/completions request -> Anthropic /v1/messages request.
static json convertReqOpenAIToAnthropic(const json& req) {
    json out;
    out["model"] = req.value("model", "");
    json sysBlocks = json::array();
    json msgs = json::array();
    json pendingToolResults = json::array();

    auto flushToolResults = [&]() {
        if (pendingToolResults.empty()) return;
        msgs.push_back({{"role", "user"}, {"content", pendingToolResults}});
        pendingToolResults = json::array();
    };

    for (const auto& m : req.value("messages", json::array())) {
        if (!m.is_object()) continue;
        const std::string role = m.value("role", "user");
        const json content = m.contains("content") ? m["content"] : json("");
        if (role == "system" || role == "developer") {
            std::string s = anthropicTextOf(content);
            if (!s.empty()) sysBlocks.push_back({{"type", "text"}, {"text", s}});
            continue;
        }
        if (role == "tool") {
            // Consecutive tool results merge into ONE user message of blocks.
            json tr;
            tr["type"] = "tool_result";
            tr["tool_use_id"] = m.value("tool_call_id", "");
            std::string inner;
            if (content.is_string()) inner = content.get<std::string>();
            else if (content.is_array()) {
                for (const auto& p : content)
                    if (p.is_object() && p.value("type", "") == "text" && p.contains("text") && p["text"].is_string()) {
                        if (!inner.empty()) inner += "\n";
                        inner += p["text"].get<std::string>();
                    }
            }
            tr["content"] = inner.empty() ? json("(no output)") : json(inner);
            pendingToolResults.push_back(tr);
            continue;
        }
        flushToolResults();
        if (role == "assistant") {
            json blocks = json::array();
            if (content.is_string()) {
                if (!content.get<std::string>().empty())
                    blocks.push_back({{"type", "text"}, {"text", content}});
            } else if (content.is_array()) {
                for (const auto& p : content)
                    if (p.is_object() && p.value("type", "") == "text" && p.contains("text") && p["text"].is_string())
                        blocks.push_back({{"type", "text"}, {"text", p["text"]}});
            }
            if (m.contains("tool_calls") && m["tool_calls"].is_array()) {
                for (const auto& tc : m["tool_calls"]) {
                    const json fn = tc.value("function", json::object());
                    json tu;
                    tu["type"] = "tool_use";
                    tu["id"] = tc.value("id", "");
                    tu["name"] = fn.value("name", "");
                    json input;
                    const json args = fn.value("arguments", json(""));
                    if (args.is_string()) {
                        try { input = json::parse(args.get<std::string>()); } catch (...) { input = json::object(); }
                    } else if (args.is_object()) input = args;
                    else input = json::object();
                    tu["input"] = input;
                    blocks.push_back(tu);
                }
            }
            if (blocks.empty()) blocks.push_back({{"type", "text"}, {"text", ""}});
            msgs.push_back({{"role", "assistant"}, {"content", blocks}});
        } else {
            // user
            if (content.is_string()) {
                msgs.push_back({{"role", "user"}, {"content", content}});
            } else if (content.is_array()) {
                json blocks = json::array();
                for (const auto& p : content) {
                    if (!p.is_object()) continue;
                    const std::string t = p.value("type", "");
                    if (t == "text") {
                        blocks.push_back({{"type", "text"}, {"text", p.value("text", "")}});
                    } else if (t == "image_url") {
                        const std::string url = p.value("image_url", json::object()).value("url", "");
                        if (url.rfind("data:", 0) == 0) {
                            // data:<media_type>;base64,<data> -> Anthropic base64 source
                            const size_t semi = url.find(';');
                            const size_t comma = url.find(',');
                            if (semi != std::string::npos && comma != std::string::npos && comma > semi) {
                                json src;
                                src["type"] = "base64";
                                src["media_type"] = url.substr(5, semi - 5);
                                src["data"] = url.substr(comma + 1);
                                blocks.push_back({{"type", "image"}, {"source", src}});
                            }
                        } else if (!url.empty()) {
                            blocks.push_back({{"type", "image"}, {"source", {{"type", "url"}, {"url", url}}}});
                        }
                    }
                }
                if (blocks.empty()) blocks.push_back({{"type", "text"}, {"text", ""}});
                msgs.push_back({{"role", "user"}, {"content", blocks}});
            } else {
                msgs.push_back({{"role", "user"}, {"content", ""}});
            }
        }
    }
    flushToolResults();

    out["messages"] = msgs;
    if (!sysBlocks.empty()) out["system"] = sysBlocks;
    for (const char* k : {"max_tokens", "temperature", "top_p"})
        if (req.contains(k)) out[k] = req[k];
    if (req.contains("stop")) out["stop_sequences"] = req["stop"];
    if (req.contains("tools") && req["tools"].is_array() && !req["tools"].empty()) {
        json tools = json::array();
        for (const auto& t : req["tools"]) {
            const json fn = t.value("function", json::object());
            if (fn.empty()) continue;
            json tool;
            tool["name"] = fn.value("name", "");
            if (fn.contains("description")) tool["description"] = fn["description"];
            tool["input_schema"] = fn.value("parameters", json::object());
            tools.push_back(tool);
        }
        if (!tools.empty()) out["tools"] = tools;
    }
    if (req.contains("tool_choice")) {
        const json tcj = req["tool_choice"];
        if (tcj.is_string()) {
            const std::string s = tcj.get<std::string>();
            if (s == "required") out["tool_choice"] = {{"type", "any"}};
            else if (s == "none") out["tool_choice"] = {{"type", "none"}};
            else out["tool_choice"] = {{"type", "auto"}};
        } else if (tcj.is_object() && tcj.contains("function")) {
            out["tool_choice"] = {{"type", "tool"}, {"name", tcj["function"].value("name", "")}};
        }
    }
    out["stream"] = req.value("stream", false);
    return out;
}

// Non-streaming response conversion. `model` is a fallback when the upstream
// body carries no model id. Usage is re-labelled to the client's dialect.
static json convertRespOpenAIToAnthropic(const json& r, const std::string& model) {
    json out;
    out["id"] = r.value("id", std::string("msg_unknown"));
    out["type"] = "message";
    out["role"] = "assistant";
    out["model"] = r.value("model", model);
    json content = json::array();
    std::string text, reasoning;
    json toolUses = json::array();
    std::string finish = "stop";
    const json chs = r.value("choices", json::array());
    if (chs.is_array() && !chs.empty()) {
        const json m = chs[0].value("message", json::object());
        if (m.contains("content") && m["content"].is_string()) text = m["content"].get<std::string>();
        if (m.contains("reasoning_content") && m["reasoning_content"].is_string())
            reasoning = m["reasoning_content"].get<std::string>();
        if (m.contains("tool_calls") && m["tool_calls"].is_array()) {
            for (const auto& tc : m["tool_calls"]) {
                const json fn = tc.value("function", json::object());
                json tu;
                tu["type"] = "tool_use";
                tu["id"] = tc.value("id", "");
                tu["name"] = fn.value("name", "");
                json input;
                const json args = fn.value("arguments", json(""));
                if (args.is_string()) {
                    try { input = json::parse(args.get<std::string>()); } catch (...) { input = json::object(); }
                } else input = json::object();
                tu["input"] = input;
                toolUses.push_back(tu);
            }
        }
        finish = chs[0].value("finish_reason", std::string("stop"));
    }
    if (!reasoning.empty())
        content.push_back({{"type", "thinking"}, {"thinking", reasoning}, {"signature", ""}});
    if (!text.empty())
        content.push_back({{"type", "text"}, {"text", text}});
    for (const auto& tu : toolUses) content.push_back(tu);
    if (content.empty()) content.push_back({{"type", "text"}, {"text", ""}});
    out["content"] = content;
    out["stop_reason"] = mapFinishToAnthropic(finish);
    out["stop_sequence"] = nullptr;
    if (r.contains("usage") && r["usage"].is_object()) {
        const json& u = r["usage"];
        json usage;
        usage["input_tokens"] = u.contains("prompt_tokens") ? u["prompt_tokens"] : u.value("input_tokens", 0);
        usage["output_tokens"] = u.contains("completion_tokens") ? u["completion_tokens"] : u.value("output_tokens", 0);
        out["usage"] = usage;
    }
    return out;
}

static json convertRespAnthropicToOpenAI(const json& r, const std::string& model) {
    json out;
    out["id"] = r.value("id", std::string("chatcmpl_unknown"));
    out["object"] = "chat.completion";
    out["created"] = NowMs() / 1000;
    out["model"] = r.value("model", model);
    std::string text, reasoning;
    json toolCalls = json::array();
    for (const auto& b : r.value("content", json::array())) {
        if (!b.is_object()) continue;
        const std::string t = b.value("type", "");
        if (t == "text" && b.contains("text") && b["text"].is_string()) {
            if (!text.empty()) text += "\n";
            text += b["text"].get<std::string>();
        } else if (t == "thinking" && b.contains("thinking") && b["thinking"].is_string()) {
            reasoning += b["thinking"].get<std::string>();
        } else if (t == "tool_use") {
            json fn;
            fn["name"] = b.value("name", "");
            const json input = b.value("input", json::object());
            fn["arguments"] = input.is_null() ? std::string("{}") : input.dump();
            toolCalls.push_back({{"id", b.value("id", "")}, {"type", "function"}, {"function", fn}});
        }
    }
    json msg;
    msg["role"] = "assistant";
    msg["content"] = text;
    if (!reasoning.empty()) msg["reasoning_content"] = reasoning;
    if (!toolCalls.empty()) msg["tool_calls"] = toolCalls;
    json choice;
    choice["index"] = 0;
    choice["message"] = msg;
    choice["finish_reason"] = mapStopToOpenAI(r.value("stop_reason", std::string("end_turn")));
    out["choices"] = json::array({choice});
    if (r.contains("usage") && r["usage"].is_object()) {
        const json& u = r["usage"];
        const int64_t inTok = u.contains("input_tokens") ? u["input_tokens"].get<int64_t>() : 0;
        const int64_t outTok = u.contains("output_tokens") ? u["output_tokens"].get<int64_t>() : 0;
        out["usage"] = {{"prompt_tokens", inTok}, {"completion_tokens", outTok}, {"total_tokens", inTok + outTok}};
    }
    return out;
}

// ── streaming converters ───────────────────────────────────────────────────
// Both wrap an "emit" callback that writes converted bytes to the downstream
// client (and records them for the log). Raw upstream bytes arrive at feed()
// at arbitrary chunk boundaries; events are processed per complete "data:"
// line, mirroring forwardToNode's own incremental line parsing.
class StreamConvBase {
public:
    explicit StreamConvBase(std::function<bool(const char*, size_t)> emit)
        : emit_(std::move(emit)) {}
    virtual ~StreamConvBase() = default;

    // Returns false when the downstream write failed (client went away).
    bool feed(const char* data, size_t len) {
        lineBuf_.append(data, len);
        size_t nl;
        while ((nl = lineBuf_.find('\n')) != std::string::npos) {
            std::string line = lineBuf_.substr(0, nl);
            lineBuf_.erase(0, nl + 1);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.rfind("data:", 0) != 0) continue;  // event:/id:/comment/blank lines
            std::string d = line.substr(5);
            while (!d.empty() && (d.front() == ' ' || d.front() == '\t')) d.erase(0, 1);
            if (d.empty() || d == "[DONE]") continue;
            try {
                if (!handleEvent(json::parse(d))) return false;
            } catch (...) { /* unparseable line: skip */ }
        }
        if (lineBuf_.size() > 4 * 1024 * 1024) lineBuf_.clear();
        // Fallback buffer for the "upstream ignored stream=true and sent one
        // plain JSON body" case: such a body has no "data:" lines, so the line
        // parser above swallows it and finish() would see an empty lineBuf_.
        // Accumulate raw bytes only until the first real SSE event shows up
        // (then this is definitely a stream and the buffer is dead weight).
        if (!sawEvent_ && rawBuf_.size() < kRawCap) rawBuf_.append(data, len);
        return true;
    }

    // Called once after the upstream stream ended: closes open blocks and
    // emits the terminating events so the client never hangs.
    virtual void finish() = 0;

protected:
    virtual bool handleEvent(const json& j) = 0;
    std::function<bool(const char*, size_t)> emit_;
    std::string lineBuf_;
    bool sawEvent_ = false;
    static const size_t kRawCap = 16 * 1024 * 1024;
    std::string rawBuf_;   // whole-body copy, only while no SSE event has been seen
};

// OpenAI chat.completion.chunk SSE -> Anthropic Messages SSE.
class OpenAISSEToAnthropic : public StreamConvBase {
public:
    OpenAISSEToAnthropic(std::function<bool(const char*, size_t)> emit, std::string model)
        : StreamConvBase(std::move(emit)), model_(std::move(model)) {
        msgId_ = makeStreamId("msg_");
    }

    void finish() override {
        // No SSE event at all: the upstream may have answered with a plain
        // JSON body despite stream=true. Convert it as one synthetic event.
        // rawBuf_ holds the whole body (a pretty-printed JSON body never has
        // "data:" lines, so lineBuf_ alone would be empty or fragmented).
        if (!sawEvent_) {
            const std::string& whole = rawBuf_.empty() ? lineBuf_ : rawBuf_;
            if (!whole.empty()) {
                try { handleEvent(synthesizeChunk(json::parse(whole))); } catch (...) {}
            }
        }
        // Snapshot first: closeBlock() erases from openBlocks_, so iterating
        // the live vector would skip every other block.
        const std::vector<int> blocks = openBlocks_;
        for (int idx : blocks) closeBlock(idx);
        openBlocks_.clear();
        emitMessageStart();  // no-op when already started
        json delta;
        delta["stop_reason"] = stopReason_.empty() ? "end_turn" : stopReason_;
        delta["stop_sequence"] = nullptr;
        json usage;
        usage["input_tokens"] = inTok_;
        usage["output_tokens"] = outTok_;
        emitEvent("message_delta", {{"type", "message_delta"}, {"delta", delta}, {"usage", usage}});
        emitEvent("message_stop", {{"type", "message_stop"}});
    }

protected:
    bool handleEvent(const json& j) override {
        sawEvent_ = true;
        if (j.contains("usage") && j["usage"].is_object()) {
            const json& u = j["usage"];
            if (u.contains("prompt_tokens") && u["prompt_tokens"].is_number_integer())
                inTok_ = u["prompt_tokens"].get<int64_t>();
            if (u.contains("completion_tokens") && u["completion_tokens"].is_number_integer())
                outTok_ = u["completion_tokens"].get<int64_t>();
        }
        const auto cit = j.find("choices");
        if (cit == j.end() || !cit->is_array() || cit->empty()) return true;
        const json& ch0 = (*cit)[0];
        const json d = ch0.value("delta", json::object());
        emitMessageStart();
        if (!d.is_object()) return true;   // some providers send "delta": null on the final chunk

        // reasoning_content -> thinking block
        if (d.contains("reasoning_content") && d["reasoning_content"].is_string()) {
            const std::string t = d["reasoning_content"].get<std::string>();
            if (!t.empty()) {
                if (!thinkingOpen_) {
                    thinkingBlock_ = nextBlock_++;
                    thinkingOpen_ = true;
                    openBlocks_.push_back(thinkingBlock_);
                    emitEvent("content_block_start", {
                        {"type", "content_block_start"}, {"index", thinkingBlock_},
                        {"content_block", {{"type", "thinking"}, {"thinking", ""}}}});
                }
                emitEvent("content_block_delta", {
                    {"type", "content_block_delta"}, {"index", thinkingBlock_},
                    {"delta", {{"type", "thinking_delta"}, {"thinking", t}}}});
            }
        }

        // content -> text block
        if (d.contains("content") && d["content"].is_string()) {
            const std::string t = d["content"].get<std::string>();
            if (!t.empty()) {
                if (!textOpen_) {
                    // Real Anthropic streams stop the thinking block before
                    // starting the text block; match that ordering.
                    if (thinkingOpen_) closeBlock(thinkingBlock_);
                    textBlock_ = nextBlock_++;
                    textOpen_ = true;
                    openBlocks_.push_back(textBlock_);
                    emitEvent("content_block_start", {
                        {"type", "content_block_start"}, {"index", textBlock_},
                        {"content_block", {{"type", "text"}, {"text", ""}}}});
                }
                emitEvent("content_block_delta", {
                    {"type", "content_block_delta"}, {"index", textBlock_},
                    {"delta", {{"type", "text_delta"}, {"text", t}}}});
            }
        }

        // tool_calls -> tool_use blocks; arguments arrive as JSON fragments
        // and are relayed as input_json_delta (Claude Code reassembles them).
        if (d.contains("tool_calls") && d["tool_calls"].is_array()) {
            for (const auto& tc : d["tool_calls"]) {
                if (!tc.is_object()) continue;
                const int idx = tc.value("index", 0);
                ToolBlk& tb = tools_[idx];
                if (!tb.started) {
                    // Anthropic blocks are sequential: stop any open text /
                    // thinking block before opening the tool block.
                    if (textOpen_) closeBlock(textBlock_);
                    if (thinkingOpen_) closeBlock(thinkingBlock_);
                    const int b = nextBlock_++;
                    tb.block = b;
                    tb.started = true;
                    openBlocks_.push_back(b);
                    std::string id = tc.value("id", "");
                    if (id.empty()) id = "toolu_" + std::to_string(idx) + "_" + std::to_string(NowMs());
                    const json fn = tc.value("function", json::object());
                    emitEvent("content_block_start", {
                        {"type", "content_block_start"}, {"index", b},
                        {"content_block", {{"type", "tool_use"}, {"id", id},
                                           {"name", fn.value("name", "")}, {"input", json::object()}}}});
                }
                const json args = tc.value("function", json::object()).value("arguments", json(""));
                if (args.is_string() && !args.get<std::string>().empty()) {
                    emitEvent("content_block_delta", {
                        {"type", "content_block_delta"}, {"index", tb.block},
                        {"delta", {{"type", "input_json_delta"}, {"partial_json", args.get<std::string>()}}}});
                }
            }
        }

        // finish_reason -> stop_reason (emitted later in finish())
        const json fr = ch0.value("finish_reason", json());
        if (fr.is_string() && !fr.get<std::string>().empty())
            stopReason_ = mapFinishToAnthropic(fr.get<std::string>());
        return true;
    }

private:
    struct ToolBlk { int block = -1; bool started = false; };

    // Rebuild a chunk-shaped event from a whole non-streaming completion so
    // the fallback path can reuse handleEvent's mapping logic.
    static json synthesizeChunk(const json& whole) {
        json fake;
        const json chs = whole.value("choices", json::array());
        if (chs.is_array() && !chs.empty()) {
            const json m = chs[0].value("message", json::object());
            json delta;
            if (m.contains("content")) delta["content"] = m["content"];
            if (m.contains("reasoning_content")) delta["reasoning_content"] = m["reasoning_content"];
            if (m.contains("tool_calls") && m["tool_calls"].is_array()) {
                // Non-streaming tool_calls entries often omit "index"; without
                // one, handleEvent()'s value("index", 0) collapses every tool
                // call into block 0. Assign positional indices.
                json tcs = json::array();
                int i = 0;
                for (const auto& tc : m["tool_calls"]) {
                    json t = tc;
                    if (t.is_object() && !t.contains("index")) t["index"] = i;
                    tcs.push_back(t);
                    ++i;
                }
                delta["tool_calls"] = tcs;
            }
            json choice;
            choice["index"] = 0;
            choice["delta"] = delta;
            choice["finish_reason"] = chs[0].value("finish_reason", json("stop"));
            fake["choices"] = json::array({choice});
        }
        if (whole.contains("usage")) fake["usage"] = whole["usage"];
        return fake;
    }

    void emitEvent(const std::string& event, const json& j) {
        const std::string s = "event: " + event + "\ndata: " + j.dump() + "\n\n";
        emit_(s.data(), s.size());
    }
    void emitMessageStart() {
        if (started_) return;
        started_ = true;
        json msg;
        msg["id"] = msgId_;
        msg["type"] = "message";
        msg["role"] = "assistant";
        msg["model"] = model_;
        msg["content"] = json::array();
        msg["stop_reason"] = nullptr;
        msg["stop_sequence"] = nullptr;
        msg["usage"] = {{"input_tokens", inTok_}, {"output_tokens", 0}};
        emitEvent("message_start", {{"type", "message_start"}, {"message", msg}});
    }
    void closeBlock(int idx) {
        emitEvent("content_block_stop", {{"type", "content_block_stop"}, {"index", idx}});
        for (auto it = openBlocks_.begin(); it != openBlocks_.end(); ++it)
            if (*it == idx) { openBlocks_.erase(it); break; }
        if (idx == textBlock_) textOpen_ = false;
        if (idx == thinkingBlock_) thinkingOpen_ = false;
    }

    std::string model_, msgId_;
    bool started_ = false;
    int nextBlock_ = 0;
    int thinkingBlock_ = -1, textBlock_ = -1;
    bool thinkingOpen_ = false, textOpen_ = false;
    std::map<int, ToolBlk> tools_;
    std::vector<int> openBlocks_;
    int64_t inTok_ = 0, outTok_ = 0;
    std::string stopReason_;
};

// Anthropic Messages SSE -> OpenAI chat.completion.chunk SSE.
class AnthropicSSEToOpenAI : public StreamConvBase {
public:
    AnthropicSSEToOpenAI(std::function<bool(const char*, size_t)> emit, std::string model)
        : StreamConvBase(std::move(emit)), model_(std::move(model)) {
        chunkId_ = makeStreamId("chatcmpl-");
    }

    void finish() override {
        if (!sawEvent_) {
            // Plain (non-SSE) Anthropic JSON body: synthesize chunks from it.
            // Parse from rawBuf_ (whole body); lineBuf_ only holds the trailing
            // fragment of a body without newlines.
            const std::string& wholeSrc = rawBuf_.empty() ? lineBuf_ : rawBuf_;
            try {
                const json whole = json::parse(wholeSrc);
                if (whole.contains("usage") && whole["usage"].is_object()) {
                    const json& u = whole["usage"];
                    if (u.contains("input_tokens")) inTok_ = u["input_tokens"].get<int64_t>();
                    if (u.contains("output_tokens")) outTok_ = u["output_tokens"].get<int64_t>();
                }
                std::string text, reasoning;
                json toolCalls = json::array();
                for (const auto& b : whole.value("content", json::array())) {
                    if (!b.is_object()) continue;
                    const std::string t = b.value("type", "");
                    if (t == "text" && b.contains("text") && b["text"].is_string()) {
                        if (!text.empty()) text += "\n";
                        text += b["text"].get<std::string>();
                    } else if (t == "thinking" && b.contains("thinking") && b["thinking"].is_string()) {
                        reasoning += b["thinking"].get<std::string>();
                    } else if (t == "tool_use") {
                        json fn;
                        fn["name"] = b.value("name", "");
                        const json input = b.value("input", json::object());
                        fn["arguments"] = input.is_null() ? std::string("{}") : input.dump();
                        toolCalls.push_back({{"id", b.value("id", "")}, {"type", "function"}, {"function", fn}});
                    }
                }
                json delta;
                delta["role"] = "assistant";
                if (!text.empty()) delta["content"] = text;
                if (!reasoning.empty()) delta["reasoning_content"] = reasoning;
                if (!toolCalls.empty()) delta["tool_calls"] = toolCalls;
                // Record the stop reason instead of emitting it here: the
                // finishReason_ chunk below would otherwise send a second,
                // potentially conflicting finish_reason to the client.
                emitChunk(delta);
                finishReason_ = mapStopToOpenAI(whole.value("stop_reason", std::string("end_turn")));
                sawEvent_ = true;
            } catch (...) {}
        }
        emitChunk(json::object(), finishReason_.empty() ? "stop" : finishReason_);
        if (inTok_ || outTok_) {
            json chunk;
            chunk["id"] = chunkId_;
            chunk["object"] = "chat.completion.chunk";
            chunk["created"] = NowMs() / 1000;
            chunk["model"] = model_;
            chunk["choices"] = json::array();
            chunk["usage"] = {{"prompt_tokens", inTok_}, {"completion_tokens", outTok_},
                              {"total_tokens", inTok_ + outTok_}};
            writeRaw(chunk);
        }
        const std::string done = "data: [DONE]\n\n";
        emit_(done.data(), done.size());
    }

protected:
    bool handleEvent(const json& j) override {
        sawEvent_ = true;
        const std::string type = j.value("type", "");
        if (type == "message_start") {
            const json m = j.value("message", json::object());
            if (!m.is_object()) return true;
            if (m.contains("model") && m["model"].is_string() && !m["model"].get<std::string>().empty())
                model_ = m["model"].get<std::string>();
            if (m.contains("usage") && m["usage"].is_object() &&
                m["usage"].contains("input_tokens") && m["usage"]["input_tokens"].is_number_integer())
                inTok_ = m["usage"]["input_tokens"].get<int64_t>();
            return true;
        }
        if (type == "content_block_start") {
            const json cb = j.value("content_block", json::object());
            if (!cb.is_object()) return true;
            const std::string bt = cb.value("type", "");
            if (bt == "text") cur_ = Kind::Text;
            else if (bt == "thinking") cur_ = Kind::Thinking;
            else if (bt == "tool_use") {
                ensureStarted();
                cur_ = Kind::Tool;
                curToolIdx_ = nextToolIdx_++;
                json tc;
                tc["index"] = curToolIdx_;
                tc["id"] = cb.value("id", "");
                tc["type"] = "function";
                tc["function"] = {{"name", cb.value("name", "")}, {"arguments", ""}};
                emitChunk({{"tool_calls", json::array({tc})}});
            }
            return true;
        }
        if (type == "content_block_delta") {
            const json d = j.value("delta", json::object());
            const std::string dt = d.value("type", "");
            if (dt == "text_delta") {
                ensureStarted();
                if (d.contains("text") && d["text"].is_string())
                    emitChunk({{"content", d["text"]}});
            } else if (dt == "thinking_delta") {
                ensureStarted();
                if (d.contains("thinking") && d["thinking"].is_string())
                    emitChunk({{"reasoning_content", d["thinking"]}});
            } else if (dt == "input_json_delta") {
                if (cur_ == Kind::Tool && curToolIdx_ >= 0 &&
                    d.contains("partial_json") && d["partial_json"].is_string()) {
                    json tc;
                    tc["index"] = curToolIdx_;
                    tc["function"] = {{"arguments", d["partial_json"].get<std::string>()}};
                    emitChunk({{"tool_calls", json::array({tc})}});
                }
            }
            // signature_delta / citations_delta: nothing to map.
            return true;
        }
        if (type == "content_block_stop") {
            if (cur_ == Kind::Tool) cur_ = Kind::None;
            return true;
        }
        if (type == "message_delta") {
            if (j.contains("delta") && j["delta"].contains("stop_reason") && j["delta"]["stop_reason"].is_string()) {
                const std::string sr = j["delta"]["stop_reason"].get<std::string>();
                if (!sr.empty()) finishReason_ = mapStopToOpenAI(sr);
            }
            if (j.contains("usage") && j["usage"].is_object()) {
                const json& u = j["usage"];
                if (u.contains("output_tokens") && u["output_tokens"].is_number_integer())
                    outTok_ = u["output_tokens"].get<int64_t>();
                if (u.contains("input_tokens") && u["input_tokens"].is_number_integer())
                    inTok_ = u["input_tokens"].get<int64_t>();
            }
            return true;
        }
        // message_stop / ping / error: finish() flushes the termination.
        return true;
    }

private:
    enum class Kind { None, Text, Thinking, Tool };

    void emitChunk(const json& delta, const json& finishReason = json()) {
        json chunk;
        chunk["id"] = chunkId_;
        chunk["object"] = "chat.completion.chunk";
        chunk["created"] = NowMs() / 1000;
        chunk["model"] = model_;
        json choice;
        choice["index"] = 0;
        choice["delta"] = delta;
        choice["finish_reason"] = finishReason;
        chunk["choices"] = json::array({choice});
        writeRaw(chunk);
    }
    void writeRaw(const json& chunk) {
        const std::string s = "data: " + chunk.dump() + "\n\n";
        emit_(s.data(), s.size());
    }
    void ensureStarted() {
        if (started_) return;
        started_ = true;
        emitChunk({{"role", "assistant"}, {"content", ""}});
    }

    std::string model_, chunkId_;
    bool started_ = false;
    Kind cur_ = Kind::None;
    int curToolIdx_ = -1, nextToolIdx_ = 0;
    int64_t inTok_ = 0, outTok_ = 0;
    std::string finishReason_;
};

int Gateway::forwardToNode(NodeState& ns, const json& req, const std::string& logicalApi,
                           bool stream,
                           httplib::DataSink* sink,
                           std::string* err, int* promptTok, int* complTok,
                           bool probeOnly,
                           std::atomic<int64_t>* progress,
                           std::atomic<int64_t>* textChars) {
    UrlParts up = splitUrlImpl(ns.node.baseUrl);
    auto cliPtr = makeClientImpl(up);
    if (!cliPtr || !cliPtr->is_valid()) { *err = "invalid node URL: " + ns.node.baseUrl; return 0; }
    httplib::ClientImpl& cli = *cliPtr;
    {
        std::lock_guard<std::mutex> lk(cfgMu_);
        cli.set_connection_timeout(cfg_.connectTimeoutSec, 0);
        cli.set_read_timeout(cfg_.firstByteTimeoutSec, 0);
    }
    cli.set_follow_location(true);

    const bool anthropic = (ns.node.protocol == "anthropic");
    const std::string upstreamPath = pathForNode(ns.node, logicalApi);
    // baseUrl may already carry a version segment (e.g. /anthropic or /v1);
    // Anthropic's own path is /v1/messages, so add the version when the base
    // does not supply one.
    std::string path = up.basePath + upstreamPath;
    if (anthropic && up.basePath.find("/v") == std::string::npos)
        path = up.basePath + "/v1" + upstreamPath;

    json body = req;
    if (stream) {
        body["stream"] = true;
        // Only the Chat Completions API understands stream_options. An openai
        // node serving an anthropic client (/v1/messages, converted response)
        // asks for it too: the final usage chunk feeds the converted
        // message_delta event, without which Claude would see 0 output tokens.
        if (!anthropic && (logicalApi == "/chat/completions" || logicalApi == "/messages"))
            body["stream_options"] = {{"include_usage", true}};
    } else {
        body["stream"] = false;
    }
    if (anthropic) {
        // Anthropic requires max_tokens; OpenAI's chat API treats it as optional.
        if (!body.contains("max_tokens")) body["max_tokens"] = 4096;
    }
    std::string payload;
    try {
        payload = body.dump();
    } catch (const std::exception& e) {
        // A request body carrying e.g. an invalid UTF-8 sequence makes nlohmann
        // throw on dump(); without this the exception would escape into the
        // chunked provider's worker thread and silently kill the process.
        *err = std::string("request dump failed: ") + e.what();
        return 502;
    }

    httplib::Headers headers = {
        {"Content-Type", "application/json"},
        {"Accept", stream ? "text/event-stream" : "application/json"},
    };
    if (!ns.node.apiKey.empty()) {
        if (anthropic) {
            // Anthropic authenticates with x-api-key plus a required version
            // header. Some gateways also accept Bearer, but x-api-key is the
            // documented form, so send it (extra_headers below can override).
            headers.emplace("x-api-key", ns.node.apiKey);
            headers.emplace("anthropic-version", "2023-06-01");
        } else {
            headers.emplace("Authorization", "Bearer " + ns.node.apiKey);
        }
    }
    try {
        json eh = json::parse(ns.node.extraHeaders.empty() ? "{}" : ns.node.extraHeaders);
        if (eh.is_object())
            for (auto& it : eh.items())
                if (it.value().is_string()) headers.emplace(it.key(), it.value().get<std::string>());
    } catch (...) {}

    if (!stream) {
        auto result = cli.Post(path, headers, payload, "application/json");
        if (!result) { *err = "connection failed: " + httplib::to_string(result.error()); return 0; }
        int status = result->status;
        if (status != 200) { *err = result->body; return status; }
        if (sink) sink->write(result->body.data(), result->body.size());
        try {
            readUsage(json::parse(result->body), promptTok, complTok);
        } catch (...) {}
        return status;
    }

    // ── streaming ───────────────────────────────────────────────────────────
    // `response_handler` fires once the status line is parsed but before any
    // body bytes arrive; that is where we decide between relaying and
    // buffering. A non-200 body stays buffered so the caller can fail over,
    // while a 200 body is relayed chunk-by-chunk (true streaming).
    std::string buffered;        // non-200 error body (for the caller's message)
    int status = 0;
    bool isOk = false;
    bool bad = false;

    // SSE lines are parsed incrementally as they arrive. A previous version kept
    // only a rolling 8KB tail and re-scanned it at the end, which lost usage for
    // the Responses API (its response.completed event carries the whole
    // accumulated response and easily exceeds 8KB, so the tail sliced it
    // mid-JSON) and could also cut a line in half.
    std::string lineBuf;
    auto handleLine = [&](const std::string& rawLine) {
        std::string line = rawLine;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.rfind("data:", 0) != 0) return;
        std::string d = line.substr(5);
        while (!d.empty() && (d.front() == ' ' || d.front() == '\t')) d.erase(0, 1);
        if (d.empty() || d == "[DONE]") return;
        try {
            auto j = json::parse(d);
            readUsage(j, promptTok, complTok);
            if (j.contains("response") && j["response"].is_object())
                readUsage(j["response"], promptTok, complTok);
            // Count produced text so the UI can show progress mid-stream. This
            // is an estimate: real token counts only arrive with the final usage
            // event, but it tracks the stream closely enough for a live counter.
            if (textChars) {
                int64_t n = 0;
                if (j.contains("choices") && j["choices"].is_array() && !j["choices"].empty()) {
                    const json& d0 = j["choices"][0].value("delta", json::object());
                    if (d0.contains("content") && d0["content"].is_string())
                        n += (int64_t)d0["content"].get<std::string>().size();
                    if (d0.contains("reasoning_content") && d0["reasoning_content"].is_string())
                        n += (int64_t)d0["reasoning_content"].get<std::string>().size();
                }
                // Anthropic: content_block_delta -> delta.text
                if (j.contains("delta") && j["delta"].is_object()) {
                    const json& dd = j["delta"];
                    if (dd.contains("text") && dd["text"].is_string())
                        n += (int64_t)dd["text"].get<std::string>().size();
                }
                // Responses API: delta is a plain string
                if (j.contains("delta") && j["delta"].is_string())
                    n += (int64_t)j["delta"].get<std::string>().size();
                if (n > 0) textChars->fetch_add(n);
            }
        } catch (...) {}
    };

    auto result = cli.Post(path, headers, payload,
        std::string("application/json"),
        httplib::ResponseHandler([&](const httplib::Response& r) -> bool {
            isOk = (r.status == 200);
            status = r.status;   // needed by probeOnly, where Post() returns an error
            // Probe-only mode: we just needed the status. Abort the body now so
            // the upstream does not generate a whole answer we would discard
            // (that doubled every streaming request's latency).
            if (probeOnly) return false;
            return true;
        }),
        httplib::ContentReceiver([&](const char* data, size_t len) -> bool {
            if (progress) progress->fetch_add((int64_t)len);
            if (isOk) {
                if (sink && !sink->write(data, len)) { bad = true; return false; }
            } else {
                if (buffered.size() < 8192) buffered.append(data, len);
                return true;
            }
            lineBuf.append(data, len);
            size_t nl;
            while ((nl = lineBuf.find('\n')) != std::string::npos) {
                handleLine(lineBuf.substr(0, nl));
                lineBuf.erase(0, nl + 1);
            }
            // Guard against a pathological single line with no newline.
            if (lineBuf.size() > 1024 * 1024) lineBuf.clear();
            return true;
        }),
        nullptr);
    if (!lineBuf.empty()) handleLine(lineBuf);
    if (probeOnly) {
        // We deliberately abandoned the body in the response handler; the
        // resulting transport error is expected. What matters is the status we
        // already captured.
        return isOk ? 200 : (status ? status : 502);
    }
    if (!result) {
        // A transport error after the body started (e.g. the downstream client
        // hung up, which httplib surfaces as "Connection handling canceled")
        // must not discard the usage and tokens we already parsed — otherwise
        // the request logs as 0/0 even though the upstream reported a total.
        if (*promptTok || *complTok) return 200;
        *err = "connection failed: " + httplib::to_string(result.error());
        return 0;
    }
    status = result->status;
    if (bad) {
        // The downstream client went away mid-stream; keep the parsed usage.
        return 200;
    }
    if (status != 200) { *err = buffered.empty() ? "upstream error" : buffered; return status; }
    return status;
}

void Gateway::handleChat(const std::string& body, httplib::Response& res) {
    handleCompletion(body, res, "/chat/completions");
}

void Gateway::handleResponses(const std::string& body, httplib::Response& res) {
    handleCompletion(body, res, "/responses");
}

// Anthropic Messages API. The request/response are passed through verbatim, so
// a client speaking Anthropic gets Anthropic back; the node's protocol decides
// whether it lands on /v1/messages or gets adapted to a chat/completions node.
void Gateway::handleMessages(const std::string& body, httplib::Response& res) {
    handleCompletion(body, res, "/messages");
}

void Gateway::handleCompletion(const std::string& body, httplib::Response& res,
                               const std::string& logicalApi) {
    json req;
    try {
        req = json::parse(body);
    } catch (...) {
        res.status = 400;
        res.set_content("{\"error\":{\"message\":\"invalid json\"}}", "application/json");
        return;
    }
    // The client-supplied model is informational for routing *unless* it
    // matches a model_map public_name (or a bound upstream model id). A binding
    // is (public alias -> one node + one upstream model): asking for that alias
    // is anchored to that node — it is the ONLY candidate, even when another
    // enabled node has a better priority, and even when the bound node cannot
    // serve. Never drift to an unrelated node: that would silently answer with
    // a different model. Unknown values (placeholders like "gpt-4", "default")
    // still fall back to plain priority routing with failover.
    std::string requestedModel = req.value("model", "");
    bool stream = req.value("stream", false);

    // Builds an API-appropriate error body (Anthropic clients expect
    // {"type":"error","error":{...}}; OpenAI clients expect {"error":{...}}).
    auto setErrorResponse = [&](int code, const std::string& msg) {
        res.status = code;
        if (logicalApi == "/messages") {
            const std::string etype = code == 400 ? "invalid_request_error"
                                    : code == 401 ? "authentication_error"
                                    : code == 429 ? "rate_limit_error"
                                    : "api_error";
            res.set_content("{\"type\":\"error\",\"error\":{\"type\":\"" + etype +
                            "\",\"message\":" + json(msg).dump() + "}}", "application/json");
        } else {
            res.set_content("{\"error\":{\"message\":" + json(msg).dump() + "}}", "application/json");
        }
    };

    auto maps = db_->listModelMaps();
    int wantNodeId = 0;
    std::string wantUpstream;
    if (!requestedModel.empty()) {
        // Exact public alias first; then accept the upstream model id itself
        // (some clients list/use the raw model rather than the alias). A map
        // row with node_id 0 is not a real binding and is ignored.
        for (auto& m : maps) {
            if (m.publicName == requestedModel && m.nodeId > 0 && !m.upstreamModel.empty()) {
                wantNodeId = m.nodeId;
                wantUpstream = m.upstreamModel;
                break;
            }
        }
        if (wantNodeId == 0) {
            for (auto& m : maps) {
                if (m.upstreamModel == requestedModel && m.nodeId > 0 && !m.upstreamModel.empty()) {
                    wantNodeId = m.nodeId;
                    wantUpstream = m.upstreamModel;
                    break;
                }
            }
        }
    }

    // Which upstream model should a given node use? For the node matched by the
    // requested alias it is that alias's upstream model; otherwise the first
    // mapping bound to the node; if the node has no binding at all, pass the
    // client value through unchanged.
    auto modelForNode = [&](const Node& n) -> std::string {
        if (n.id == wantNodeId && !wantUpstream.empty()) return wantUpstream;
        for (auto& m : maps) {
            if (m.nodeId == n.id && !m.upstreamModel.empty()) return m.upstreamModel;
        }
        return requestedModel;
    };

    std::vector<std::shared_ptr<NodeState>> cands;
    std::string blockReason;   // set when a model-matched node cannot serve
    {
        std::lock_guard<std::mutex> lk(nodesMu_);
        int64_t now = NowMs();
        if (wantNodeId > 0) {
            // Anchored: only the bound node may serve this request.
            bool found = false;
            for (auto& p : nodes_) {
                if (p->node.id != wantNodeId) continue;
                found = true;
                if (!p->node.enabled) {
                    blockReason = "model '" + requestedModel + "' is bound to node '" +
                                  p->node.name + "', which is disabled";
                } else {
                    // Cooldown is deliberately ignored here: with failover
                    // forbidden there is nothing to fall back to, so try the
                    // node again instead of rejecting while it may have recovered.
                    cands.push_back(p);
                }
                break;
            }
            if (!found) {
                blockReason = "model '" + requestedModel + "' is bound to node id " +
                              std::to_string(wantNodeId) + ", which no longer exists";
            }
        } else {
            for (auto& p : nodes_) {
                if (!p->node.enabled) continue;
                if (p->failUntil.load() > now) continue;   // cooling down
                cands.push_back(p);
            }
            // Tie-break equal priorities by id so the order matches the node
            // table and does not depend on std::sort's unspecified ordering.
            std::sort(cands.begin(), cands.end(),
                      [](const std::shared_ptr<NodeState>& a, const std::shared_ptr<NodeState>& b) {
                          if (a->node.priority != b->node.priority)
                              return a->node.priority < b->node.priority;
                          return a->node.id < b->node.id;
                      });
        }
    }

    RequestLog log;
    log.model = requestedModel;
    log.stream = stream;
    log.reqBody = body;

    if (cands.empty()) {
        const int code = 503;
        const std::string msg = blockReason.empty() ? std::string("no available nodes") : blockReason;
        setErrorResponse(code, msg);
        log.ts = NowMs();
        log.status = code;
        log.error = msg;
        db_->logRequest(log);
        glog("req: " + logicalApi + " model=" + requestedModel + " -> " + std::to_string(code) +
             " (" + msg.substr(0, 120) + ")");
        return;
    }

    int retries = 2;
    { std::lock_guard<std::mutex> lk(cfgMu_); retries = std::max(0, cfg_.retriesPerNode); }

    bool responded = false;
    int finalStatus = 502;
    std::string finalError;
    int ptok = 0, ctok = 0;
    std::shared_ptr<NodeState> served;
    std::string servedModel;     // the upstream model actually used
    std::string okBody;          // non-streaming upstream body

    for (auto& ns : cands) {
        bool hardFail = false;
        // Rewrite the model for this specific node; the client's value is ignored.
        json nodeReq = req;
        std::string upstreamModel = modelForNode(ns->node);
        if (!upstreamModel.empty()) nodeReq["model"] = upstreamModel;
        // Cross-protocol pairs get the request converted before the probe too,
        // otherwise a strict upstream rejects the foreign-shaped body with 400.
        // nlohmann's value()/get<> throw on null members; an uncaught throw in
        // a handler kills the server thread, so fall back to passthrough.
        const ConvDir probeDir = convDirFor(ns->node, logicalApi);
        try {
            if (probeDir == ConvDir::AnthropicToOpenAI) nodeReq = convertReqAnthropicToOpenAI(nodeReq);
            else if (probeDir == ConvDir::OpenAIToAnthropic) nodeReq = convertReqOpenAIToAnthropic(nodeReq);
        } catch (...) { /* malformed body: forward verbatim (old behaviour) */ }

        for (int attempt = 0; attempt <= retries && !responded; ++attempt) {
            if (attempt > 0) Sleep(1000 * attempt);

            std::string err;
            int p = 0, c = 0;
            int status;

            if (!stream) {
                // Collect the body in memory; it becomes the client response.
                httplib::DataSink buf;
                std::string acc;
                buf.write = [&acc](const char* d, size_t n) -> bool {
                    acc.append(d, n);
                    return true;
                };
                status = forwardToNode(*ns, nodeReq, logicalApi, false, &buf, &err, &p, &c);
                if (status == 200) { okBody.swap(acc); servedModel = upstreamModel; }
            } else {
                // Probe: ask the upstream for the status only, then abandon the
                // body. This keeps failover possible (nothing is committed to
                // the client yet) at the cost of one extra round trip rather
                // than a whole extra generation.
                status = forwardToNode(*ns, nodeReq, logicalApi, true, nullptr, &err, &p, &c,
                                       /*probeOnly=*/true);
                if (status == 200) { p = 0; c = 0; servedModel = upstreamModel; }
            }

            if (status == 200) {
                responded = true;
                served = ns;
                if (!stream) { ptok = p; ctok = c; }
                break;
            }

            finalStatus = status >= 400 ? status : 502;
            finalError = err;
            log.respBody = err;
            if (status >= 400 && status != 429) { hardFail = true; break; }
        }
        if (responded) break;
        markFailed(*ns, hardFail);
    }

    if (responded) {
        // Commit point for both modes: a successful probe or body means the node
        // is healthy again, regardless of how the response is then delivered.
        served->lastUsedMs.store(NowMs());
        served->consecutiveFails.store(0);
        if (stream) {
            // The node is healthy and holds its slot; stream the real response
            // through to the client now. The handler returns before the provider
            // and releaser run, so EVERYTHING they touch must be captured by
            // value (shared_ptr) — reference captures would dangle and crash.
            auto bodyNs = served;   // shared_ptr copy: keeps the node alive for the provider
            json streamReq = req;
            if (!servedModel.empty()) streamReq["model"] = servedModel;
            // Same conversion as the probe used, so the real stream sends the
            // shape the node actually speaks.
            const ConvDir dir = convDirFor(bodyNs->node, logicalApi);
            try {
                if (dir == ConvDir::AnthropicToOpenAI) streamReq = convertReqAnthropicToOpenAI(streamReq);
                else if (dir == ConvDir::OpenAIToAnthropic) streamReq = convertReqOpenAIToAnthropic(streamReq);
            } catch (...) { /* malformed body: forward verbatim (old behaviour) */ }
            auto reqCopy = std::make_shared<json>(streamReq);
            auto st = std::make_shared<StreamState>();
            st->err = std::make_shared<std::string>();
            auto dbCopy = db_;
            auto pathCopy = std::make_shared<std::string>(logicalApi);
            int nodeId = bodyNs->node.id;
            std::string nodeName = bodyNs->node.name;
            std::string sModel = servedModel;

            // Insert the row NOW (status 200, finished=0) so the request shows up
            // in the log immediately instead of only when the stream ends. If the
            // client disconnects mid-stream the releaser may never run, and the
            // row would otherwise never exist at all.
            RequestLog pending = log;
            pending.status = 200;
            pending.nodeId = nodeId;
            pending.nodeName = nodeName;
            pending.upstreamModel = sModel;
            pending.finished = false;
            pending.ts = NowMs();
            int64_t rowId = db_->logRequest(pending);
            auto rowIdCopy = std::make_shared<int64_t>(rowId);
            auto logCopy = std::make_shared<RequestLog>(pending);

            // Publish live counters so the GUI can show progress mid-stream.
            st->rowId = rowId;
            {
                std::lock_guard<std::mutex> lk(liveMu_);
                LiveEntry e;
                e.info.rowId = rowId;
                e.info.nodeId = nodeId;
                e.info.nodeName = nodeName;
                e.info.model = sModel;
                e.info.startedMs = pending.ts;
                e.state = st;
                live_[rowId] = e;
            }
            auto liveSelf = this;
            auto liveId = rowId;
            inFlight_.fetch_add(1);
            glog("stream start: row=" + std::to_string(rowId) + " node=" + nodeName +
                 " model=" + requestedModel + " -> " + sModel + " req=" +
                 std::to_string(log.reqBody.size()) + "B conv=" + std::to_string((int)dir));

            res.status = 200;
            res.set_header("Cache-Control", "no-cache");
            res.set_header("X-Accel-Buffering", "no");
            res.set_chunked_content_provider("text/event-stream",
                [this, bodyNs, reqCopy, pathCopy, st, dir, sModel](size_t, httplib::DataSink& sink) -> bool {
                    // httplib re-invokes this provider while the previous call
                    // reported data was still being written. Run the upstream
                    // stream exactly once, then finish the chunked response with
                    // sink.done() and return true — returning false instead would
                    // mark the response as Error::Canceled, which skips the
                    // terminating chunk and never runs the releaser.
                    // Everything below is wrapped: this runs in an httplib worker
                    // thread outside routing()'s try/catch, so an exception would
                    // terminate the process silently.
                    bool first = false;
                    {
                        std::lock_guard<std::mutex> lk(st->mu);
                        if (!st->done) { st->done = true; first = true; }
                    }
                    if (!first) { sink.done(); return true; }

                    // Tee the stream into st->resp so the log keeps what the
                    // client actually receives, while still relaying downstream.
                    // With conversion active, what is recorded is the converted
                    // stream (the client's dialect), not the raw upstream bytes.
                    // st->mu is held for the whole run: the forwardToNode reader
                    // thread calls `record` concurrently with whatever else the
                    // stream state sees.
                    std::lock_guard<std::mutex> lk(st->mu);
                    auto record = [&sink, st](const char* d, size_t n) -> bool {
                        if (st->resp.size() < StreamState::kRespCap) {
                            st->resp.append(d, n);
                            if (st->resp.size() > StreamState::kRespCap) st->resp.resize(StreamState::kRespCap);
                        }
                        return sink.write(d, n);
                    };

                    // Cross-protocol pair: translate the upstream SSE into the
                    // client's dialect on the fly. Same-protocol stays passthrough.
                    std::unique_ptr<StreamConvBase> conv;
                    if (dir == ConvDir::AnthropicToOpenAI)
                        conv = std::make_unique<OpenAISSEToAnthropic>(record, sModel);
                    else if (dir == ConvDir::OpenAIToAnthropic)
                        conv = std::make_unique<AnthropicSSEToOpenAI>(record, sModel);

                    httplib::DataSink out;
                    if (conv) {
                        StreamConvBase* c = conv.get();
                        out.write = [c](const char* d, size_t n) -> bool { return c->feed(d, n); };
                    } else {
                        out.write = record;
                    }
                    try {
                        forwardToNode(*bodyNs, *reqCopy, *pathCopy, true, &out,
                                      st->err.get(), &st->promptTok, &st->complTok,
                                      /*probeOnly=*/false,
                                      &st->bytes, &st->textChars);
                    } catch (const std::exception& e) {
                        glog(std::string("stream provider exception: ") + e.what());
                    } catch (...) {
                        glog("stream provider exception: unknown");
                    }
                    // Flush terminating events (message_stop / [DONE]) even if
                    // the upstream ended abruptly, so the client never hangs.
                    try { if (conv) conv->finish(); } catch (...) {}
                    return true;
                },
                [dbCopy, logCopy, st, rowIdCopy, liveSelf, liveId](bool) {
                    {
                        std::lock_guard<std::mutex> lk(liveSelf->liveMu_);
                        liveSelf->live_.erase(liveId);
                    }
                    RequestLog l = *logCopy;
                    l.id = *rowIdCopy;
                    l.status = 200;
                    l.promptTokens = st->promptTok;
                    l.completionTokens = st->complTok;
                    {
                        std::lock_guard<std::mutex> lk(st->mu);
                        l.respBody = st->resp;
                    }
                    l.finished = true;
                    if (!st->err->empty()) l.error = *st->err;
                    dbCopy->updateRequest(l);
                    liveSelf->inFlight_.fetch_sub(1);
                    glog("stream end: row=" + std::to_string(*rowIdCopy) +
                         " tokens=" + std::to_string(l.promptTokens) + "/" +
                         std::to_string(l.completionTokens) +
                         " resp=" + std::to_string(l.respBody.size()) + "B" +
                         (l.error.empty() ? "" : " err=" + l.error.substr(0, 200)));
                });
            return;
        }
    }

    // Non-streaming success (streaming returned above via the releaser).
    log.ts = NowMs();
    if (responded) {
        // Cross-protocol pair: convert the response body into the client's
        // dialect. Tokens were already parsed from the raw upstream body.
        std::string respBody = okBody;
        const ConvDir dir = convDirFor(served->node, logicalApi);
        if (dir != ConvDir::None) {
            try {
                const json rj = json::parse(okBody);
                respBody = (dir == ConvDir::AnthropicToOpenAI)
                    ? convertRespOpenAIToAnthropic(rj, servedModel).dump()
                    : convertRespAnthropicToOpenAI(rj, servedModel).dump();
            } catch (...) { /* not JSON after all: forward as-is */ }
        }
        res.status = 200;
        res.set_content(respBody, "application/json");
        log.status = 200;
        log.nodeId = served->node.id;
        log.nodeName = served->node.name;
        log.upstreamModel = servedModel;
        log.promptTokens = ptok;
        log.completionTokens = ctok;
        log.respBody = respBody;
        glog("req: " + logicalApi + " model=" + requestedModel + " -> node=" + served->node.name +
             " upmodel=" + servedModel + " tokens=" + std::to_string(ptok) + "/" +
             std::to_string(ctok) + " resp=" + std::to_string(respBody.size()) + "B");
    } else {
        int code = finalStatus >= 400 ? finalStatus : 502;
        const std::string msg = finalError.substr(0, 500);
        setErrorResponse(code, msg);
        log.status = code;
        log.error = finalError.substr(0, 1000);
        if (log.respBody.empty()) log.respBody = finalError;
        glog("req: " + logicalApi + " model=" + requestedModel + " -> " +
             std::to_string(code) + " (" + msg.substr(0, 160) + ")");
    }
    db_->logRequest(log);
}
