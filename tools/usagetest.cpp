// Verify the SSE usage parser against both API shapes, including a
// response.completed event whose payload is far larger than the old 8KB tail.
#include <cstdio>
#include <string>
#include <fstream>
#include "njson.hpp"
#include <httplib.h>

static int promptTok = 0, complTok = 0;

static void readUsage(const json& j) {
    if (!j.is_object() || !j.contains("usage") || !j["usage"].is_object()) return;
    const json& u = j["usage"];
    if (u.contains("prompt_tokens")) promptTok = u.value("prompt_tokens", promptTok);
    else if (u.contains("input_tokens")) promptTok = u.value("input_tokens", promptTok);
    if (u.contains("completion_tokens")) complTok = u.value("completion_tokens", complTok);
    else if (u.contains("output_tokens")) complTok = u.value("output_tokens", complTok);
}

// Mirrors Gateway::forwardToNode's incremental line parser.
static void feed(const std::string& chunk, std::string& lineBuf) {
    lineBuf += chunk;
    size_t nl;
    while ((nl = lineBuf.find('\n')) != std::string::npos) {
        std::string line = lineBuf.substr(0, nl);
        lineBuf.erase(0, nl + 1);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.rfind("data:", 0) != 0) continue;
        std::string d = line.substr(5);
        while (!d.empty() && (d.front() == ' ' || d.front() == '\t')) d.erase(0, 1);
        if (d.empty() || d == "[DONE]") continue;
        try {
            auto j = json::parse(d);
            readUsage(j);
            if (j.contains("response") && j["response"].is_object()) readUsage(j["response"]);
        } catch (...) {}
    }
}

int main() {
    std::ofstream log("usagetest.log");

    // --- chat/completions: usage on its own final chunk ---
    promptTok = complTok = 0;
    {
        std::string buf;
        feed("data: {\"choices\":[{\"delta\":{\"content\":\"hi\"}}]}\n\n", buf);
        feed("data: {\"choices\":[],\"usage\":{\"prompt_tokens\":11,\"completion_tokens\":22}}\n\n", buf);
        feed("data: [DONE]\n\n", buf);
        log << "chat: " << promptTok << "/" << complTok
            << (promptTok == 11 && complTok == 22 ? "  PASS" : "  FAIL") << "\n";
    }

    // --- responses: usage nested in response.completed, payload > 8KB ---
    promptTok = complTok = 0;
    {
        std::string buf;
        feed("event: response.output_text.delta\n", buf);
        feed("data: {\"type\":\"response.output_text.delta\",\"delta\":\"hello\"}\n\n", buf);
        // Build a response.completed event carrying a big accumulated object.
        json resp;
        resp["id"] = "resp_abc";
        resp["object"] = "response";
        resp["model"] = "qwen3.8-27b";
        std::string filler(60000, 'x');
        resp["output"] = json::array({ {{"type","message"}, {"content", json::array({ {{"type","output_text"},{"text",filler}} })}} });
        resp["usage"] = {{"input_tokens", 59}, {"output_tokens", 1234}};
        json ev = {{"type","response.completed"}, {"response", resp}};
        feed("event: response.completed\n", buf);
        feed("data: " + ev.dump() + "\n\n", buf);
        log << "responses (>8KB event): " << promptTok << "/" << complTok
            << (promptTok == 59 && complTok == 1234 ? "  PASS" : "  FAIL") << "\n";
    }

    // --- split across chunk boundaries mid-line ---
    promptTok = complTok = 0;
    {
        std::string buf;
        feed("data: {\"usage\":{\"input_tok", buf);
        feed("ens\":7,\"output_tokens\":9}}\n\n", buf);
        log << "split across chunks: " << promptTok << "/" << complTok
            << (promptTok == 7 && complTok == 9 ? "  PASS" : "  FAIL") << "\n";
    }

    // --- many small deltas, usage at the very end (>8KB total) ---
    promptTok = complTok = 0;
    {
        std::string buf;
        std::string d(400, 'y');
        for (int i = 0; i < 40; i++)
            feed("data: {\"choices\":[{\"delta\":{\"content\":\"" + d + "\"}}]}\n\n", buf);
        feed("data: {\"choices\":[],\"usage\":{\"prompt_tokens\":5,\"completion_tokens\":6}}\n\n", buf);
        feed("data: [DONE]\n\n", buf);
        log << "long stream (>8KB total): " << promptTok << "/" << complTok
            << (promptTok == 5 && complTok == 6 ? "  PASS" : "  FAIL") << "\n";
    }

    log.close();
    return 0;
}
