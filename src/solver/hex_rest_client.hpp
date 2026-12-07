// hex_rest_client.hpp — Minimal HTTP REST client for the HEXUDON match server
// (https://hexudon.hairbui76.id.vn). Zero external deps: uses POSIX sockets
// for plain http and curl for https (TLS by hand is out of scope). Requests
// are authenticated with a JWT bearer token loaded from the environment.
//
// Endpoints consumed (OpenAPI "Play" + "Config" tags):
//   GET  /api/game/board?game_id=...        -> map, spots, days, fuel, thresholds
//   POST /api/game/agent-types              -> {game_id, types:[0/1,...]}
//   GET  /api/game/day?game_id=...          -> positions, fuel, traffic, deadline
//   POST /api/game/actions                  -> {game_id, day, actions:[[...],...]}
//   GET  /api/game/state?game_id=...        -> match clock/status
#pragma once
#include <string>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#ifdef _WIN32
#  include <process.h>          // _getpid
#  include <direct.h>           // _mkdir not needed but standard
#  define HEX_GETPID() _getpid()
#else
#  include <unistd.h>
#  define HEX_GETPID() getpid()
#endif

namespace hexudon {

struct HttpResponse {
    long status = 0;      // 0 = transport error
    std::string body;
    bool ok2xx() const { return status >= 200 && status < 300; }
};

class RestClient {
public:
    RestClient(std::string baseUrl, std::string bearerToken)
        : baseUrl_(stripSlash(std::move(baseUrl))), token_(std::move(bearerToken)) {}

    HttpResponse get(const std::string& pathWithQuery) const {
        return curl(pathWithQuery, "", false);
    }
    HttpResponse post(const std::string& path, const std::string& jsonBody) const {
        return curl(path, jsonBody, true);
    }

private:
    std::string baseUrl_, token_;

    static std::string stripSlash(std::string s) {
        while (!s.empty() && s.back() == '/') s.pop_back();
        return s;
    }

    // Runs curl via popen capturing stdout; body on stdin for POST.
    // Escaping is safe here: inputs are constructed by us (JSON, ids).
    HttpResponse curl(const std::string& path, const std::string& body, bool isPost) const {
        std::string url = baseUrl_ + path;
        // POST: write body to a temp file and let curl write its response to a
        // temp file too (popen "w" leaks curl's stdout to OUR stdout and gives
        // us no way to read the response — the cause of the phantom "HTTP 0").
        std::string respFile = tmpPath_("hexresp");
        std::string bodyFile = tmpPath_("hexbody");
        // Windows cmd.exe quoting (2026-12-07 port): cmd strips DOUBLE
        // quotes, not single; curl.exe (Win10 1803+) takes the same flags.
        // The command is still constructed from our own values only.
#ifdef _WIN32
        std::string q = "\"";
        std::string cmd = "curl -s -m 30 -w \"\\n%{http_code}\""
                          " -H \"Content-Type: application/json\""
                          " -H \"User-Agent: Mozilla/5.0 (compatible; hexudon-bot/1.0)\"";
        cmd += " -H \"Authorization: Bearer " + token_ + "\"";
        if (isPost) {
            {
                FILE* bf = fopen(bodyFile.c_str(), "wb");
                if (bf) { fwrite(body.data(), 1, body.size(), bf); fclose(bf); }
            }
            cmd += " -X POST --data-binary @" + bodyFile;
        }
        cmd += " " + q + url + q + " > " + q + respFile + q;
#else
        std::string cmd = "curl -s -m 30 -w '\\n%{http_code}' -H 'Content-Type: application/json'"
                          " -H 'User-Agent: Mozilla/5.0 (compatible; hexudon-bot/1.0)'";
        cmd += " -H 'Authorization: Bearer " + token_ + "'";
        if (isPost) {
            {
                FILE* bf = fopen(bodyFile.c_str(), "wb");
                if (bf) { fwrite(body.data(), 1, body.size(), bf); fclose(bf); }
            }
            cmd += " -X POST --data-binary @" + bodyFile;
        }
        cmd += " '" + url + "' > '" + respFile + "'";
#endif
        int rc = ::system(cmd.c_str());
        (void)rc;
        HttpResponse r;
        std::string out = readFileOrEmpty_(respFile);
        ::remove(respFile.c_str());
        if (isPost) ::remove(bodyFile.c_str());
        size_t nl = out.rfind('\n');
        if (nl == std::string::npos) return r;
        r.status = strtol(out.c_str() + nl + 1, nullptr, 10);
        // body = everything up to (and excluding) that last newline; the -w
        // output begins right after the body's trailing newline
        size_t cut = (nl > 0 && out[nl-1] != '\n') ? out.rfind('\n', nl - 1) : std::string::npos;
        r.body = out.substr(0, (cut == std::string::npos) ? nl : cut + 1);
        if (!r.body.empty() && r.body.back() == '\n') r.body.pop_back();
        return r;
    }

private:
    static std::string tmpPath_(const char* tag) {
        static int seq = 0;
        char buf[160];
#ifdef _WIN32
        // %TEMP% (e.g. C:\Users\x\AppData\Local\Temp) — /tmp does not exist.
        const char* tdir = getenv("TEMP");
        if (!tdir || !*tdir) tdir = ".";
        snprintf(buf, sizeof buf, "%s\\hex_%s_%d_%ld", tdir, tag, seq++, (long)HEX_GETPID());
#else
        snprintf(buf, sizeof buf, "/tmp/hex_%s_%d_%ld", tag, seq++, (long)HEX_GETPID());
#endif
        return buf;
    }
    static std::string readFileOrEmpty_(const std::string& p) {
        std::string out;
        FILE* f = fopen(p.c_str(), "rb");
        if (!f) return out;
        char buf[1 << 14];
        size_t n;
        while ((n = fread(buf, 1, sizeof buf, f)) > 0) out.append(buf, n);
        fclose(f);
        return out;
    }
};

} // namespace hexudon
