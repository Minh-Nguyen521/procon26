// io_adapter.hpp — Dual Stdio / REST-HTTP JSON I/O. Hand-rolled writer +
// minimal reader; REST_HTTP mode posts the same JSON payloads to a base URL
// (curl-based; keeps binary dependency-light).
#pragma once
#include "config.hpp"
#include <string>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sstream>

namespace hexudon {

// Buffered stdio I/O: one shot read of stdin, buffered writes.
class StdioAdapter {
public:
    static std::string readAll() {
        std::string data;
        char buf[1 << 16];
        size_t n;
        while ((n = fread(buf, 1, sizeof buf, stdin)) > 0) data.append(buf, n);
        return data;
    }
    static void writeAll(const std::string& s) {
        fwrite(s.data(), 1, s.size(), stdout);
        fflush(stdout);
    }
};

// REST adapter: POST JSON to baseUrl for each message exchange.
class HttpRestAdapter {
public:
    explicit HttpRestAdapter(std::string baseUrl) : baseUrl_(std::move(baseUrl)) {}
    std::string post(const std::string& path, const std::string& body) {
        std::string url = baseUrl_ + path;
        std::string cmd = "curl -s -X POST -H 'Content-Type: application/json' --data @- '" + url + "'";
        FILE* p = popen(cmd.c_str(), "w"); // NOLINT: intentional shell-out for REST mode
        if (!p) return {};
        fwrite(body.data(), 1, body.size(), p);
        FILE* out = pclose(p) ? nullptr : nullptr;
        (void)out;
        return {};
    }
private:
    std::string baseUrl_;
};

// Tiny JSON builder for outgoing plan messages (no allocation-heavy libs).
struct JsonWriter {
    std::ostringstream oss;
    void beginObject() { commaCheck(); oss << "{"; justOpened_ = true; }
    void endObject()   { oss << "}"; justOpened_ = false; pendingComma_ = true; }
    void beginArray()  { commaCheck(); oss << "["; justOpened_ = true; }
    void endArray()    { oss << "]"; justOpened_ = false; pendingComma_ = true; }
    void key(const std::string& k) {
        commaCheck();
        oss << "\"" << k << "\":";
    }
    void value(long long v) { commaCheck(); oss << v; pendingComma_ = true; }
    void value(const std::string& v) { commaCheck(); oss << "\"" << v << "\""; pendingComma_ = true; }
    void commaCheck() {
        if (justOpened_) { justOpened_ = false; pendingComma_ = false; return; }
        if (pendingComma_) { oss << ","; pendingComma_ = false; }
    }
    std::string str() const { return oss.str(); }
private:
    bool justOpened_ = false;
    bool pendingComma_ = false;
};

inline std::string serializePlanResponse(const DayPlan& plan, int accepted) {
    JsonWriter w;
    w.beginObject();
    w.key("accepted"); w.value(accepted);
    w.key("agents"); w.beginArray();
    for (size_t a = 0; a < plan.perAgent.size(); ++a) {
        w.beginObject();
        w.key("actions"); w.beginArray();
        for (const auto& act : plan.perAgent[a]) {
            w.beginObject();
            w.key("t"); w.value(act.kind == Action::MOVE ? "MOVE" : "WAIT");
            if (act.kind == Action::MOVE) { w.key("target"); w.value(act.target); }
            else { w.key("k"); w.value(act.k); }
            w.endObject();
        }
        w.endArray();
        w.endObject();
    }
    w.endArray();
    w.endObject();
    return w.str();
}

} // namespace hexudon
