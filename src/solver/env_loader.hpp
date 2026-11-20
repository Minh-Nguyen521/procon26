// env_loader.hpp — Loads .env (KEY=VALUE lines) into a lookup map; real
// environment variables override .env values. No external dependency.
#pragma once
#include <string>
#include <fstream>
#include <unordered_map>
#include <cstdlib>
#include <algorithm>

namespace hexudon {

inline std::unordered_map<std::string, std::string> loadDotEnv(const std::string& path = ".env") {
    std::unordered_map<std::string, std::string> vars;
    std::ifstream f(path);
    if (!f) return vars;
    std::string line;
    while (std::getline(f, line)) {
        // trim
        auto isSp = [](char c){ return c==' '||c=='\t'||c=='\r'; };
        line.erase(0, line.find_first_not_of(" \t\r"));
        size_t end = line.find_last_not_of(" \t\r");
        if (end == std::string::npos) continue;
        line = line.substr(0, end + 1);
        if (line.empty() || line[0] == '#') continue;
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string key = line.substr(0, eq);
        std::string val = line.substr(eq + 1);
        // trim spaces around value before quote-stripping
        size_t vs = val.find_first_not_of(" \t");
        size_t ve = val.find_last_not_of(" \t\r");
        if (vs == std::string::npos) val.clear();
        else val = val.substr(vs, ve - vs + 1);
        // strip optional quotes
        if (val.size() >= 2 && ((val.front()=='"' && val.back()=='"') || (val.front()=='\'' && val.back()=='\'')))
            val = val.substr(1, val.size() - 2);
        if (!key.empty()) vars[key] = val;
    }
    return vars;
}

class Env {
public:
    static const Env& instance() {
        static Env e; // loads .env once
        return e;
    }
    static Env& mutableInstance() { return const_cast<Env&>(instance()); }
    // re-read .env from disk (hot-reload path, e.g. after a 401 when the
    // operator pastes a fresh JWT); real env vars still override, so a reload
    // can only help when the value lives in the FILE.
    void reload() { vars_ = loadDotEnv(); }
    // real env overrides .env
    std::string get(const std::string& key, const std::string& fallback = "") const {
        const char* v = getenv(key.c_str());
        if (v) return v;
        auto it = vars_.find(key);
        return it != vars_.end() ? it->second : fallback;
    }
    bool has(const std::string& key) const {
        return getenv(key.c_str()) != nullptr || vars_.count(key) > 0;
    }
private:
    Env() : vars_(loadDotEnv()) {}
    std::unordered_map<std::string, std::string> vars_;
};

} // namespace hexudon
