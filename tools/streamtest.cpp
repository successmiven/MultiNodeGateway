// Standalone harness: exercise the exact streaming call path
// (client POST + ContentReceiver) against the upstream, outside the gateway.
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <cstdio>
#include <string>
#include <fstream>
#include "../third_party/httplib.h"

int main() {
    std::ofstream log("streamtest.log");
    auto put = [&](const std::string& s) { log << s << "\n"; log.flush(); };

    put("start");
    httplib::Client cli("127.0.0.1", 18200);
    cli.set_connection_timeout(5, 0);
    cli.set_read_timeout(120, 0);
    put(std::string("is_valid=") + (cli.is_valid() ? "1" : "0"));

    std::string payload = R"({"model":"qwen3.8-27b","messages":[{"role":"user","content":"Say hi"}],"max_tokens":16,"stream":true,"stream_options":{"include_usage":true}})";
    httplib::Headers headers = {{"Content-Type", "application/json"}, {"Accept", "text/event-stream"}};

    int status = 0;
    size_t total = 0;
    int calls = 0;

    auto result = cli.Post("/v1/chat/completions", headers, payload,
        std::string("application/json"),
        httplib::ContentReceiver([&](const char* data, size_t len) -> bool {
            calls++;
            total += len;
            if (calls <= 3) put("  recv " + std::to_string(len) + " bytes");
            return true;
        }),
        nullptr);

    put(std::string("result=") + (result ? "ok" : "null"));
    if (result) put("status=" + std::to_string(result->status));
    else put("error=" + httplib::to_string(result.error()));
    put("calls=" + std::to_string(calls) + " total=" + std::to_string(total));

    // Second call: the gateway makes a probe call first, then a body call.
    // Verify a second sequential call on a fresh client also works.
    httplib::Client cli2("127.0.0.1", 18200);
    cli2.set_connection_timeout(5, 0);
    cli2.set_read_timeout(120, 0);
    size_t total2 = 0; int calls2 = 0;
    auto r2 = cli2.Post("/v1/chat/completions", headers, payload,
        std::string("application/json"),
        httplib::ContentReceiver([&](const char*, size_t len) -> bool { calls2++; total2 += len; return true; }),
        nullptr);
    put("second: result=" + std::string(r2 ? "ok" : "null") + " calls=" + std::to_string(calls2) + " total=" + std::to_string(total2));
    if (!r2) put("second error=" + httplib::to_string(r2.error()));

    put("done");
    log.close();
    return 0;
}
