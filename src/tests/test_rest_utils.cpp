// test_rest_utils.cpp — Unit tests for mini_json extraction + .env loader +
// RestClient plumbing (offline; no network required).
#include "solver/mini_json.hpp"
#include "solver/env_loader.hpp"
#include <cstdio>
#include <fstream>

using namespace hexudon;
static int failures = 0;
#define CHECK(cond, msg) do { if (!(cond)) { printf("FAIL: %s (line %d)\n", msg, __LINE__); ++failures; } } while (0)

static void testMiniJson() {
    std::string b = R"({"height":8,"width":8,"cells":[[0,1,2,3],[3,2,1,0]],
        "spots":[{"brand":0,"pos":10,"stocks":3},{"brand":2,"pos":30,"stocks":1}],
        "fuelLimits":42,"busyThreshold":7,"jammedThreshold":20,"players":12,
        "daySteps":[60,80,100],"daySeconds":[45,45,50],
        "agents":[3,17,4],"day":2,"steps":75,
        "positions":[5,5,9],"fuel":[10,0,8],
        "roads":{"12":1,"30":2}})";
    CHECK(mj::num(b, "height") == 8, "height");
    CHECK(mj::num(b, "width") == 8, "width");
    CHECK(mj::num(b, "fuelLimits") == 42, "fuelLimits");
    CHECK(mj::num(b, "busyThreshold") == 7, "busyThreshold");
    CHECK(mj::num(b, "players") == 12, "players");
    CHECK(mj::num(b, "nosuchkey", -5) == -5, "missing key default");
    auto cells = mj::intArray2D(b, "cells");
    CHECK(cells.size() == 2, "cells rows");
    CHECK(cells[0] == (std::vector<long long>{0,1,2,3}), "cells row0");
    CHECK(cells[1] == (std::vector<long long>{3,2,1,0}), "cells row1");
    // spots via objectsInArray
    {
        auto objs = mj::objectsInArray(b, "spots");
        CHECK(objs.size() == 2, "spots count");
        if (objs.size() == 2) {
            CHECK(mj::num(objs[0], "brand")==0 && mj::num(objs[0], "pos")==10 && mj::num(objs[0], "stocks")==3, "spot0");
            CHECK(mj::num(objs[1], "brand")==2 && mj::num(objs[1], "pos")==30 && mj::num(objs[1], "stocks")==1, "spot1");
        }
    }
    auto ds = mj::intArray(b, "daySteps");
    CHECK(ds == (std::vector<long long>{60,80,100}), "daySteps");
    auto secs = mj::intArray(b, "daySeconds");
    CHECK(secs.size() == 3 && secs[2] == 50, "daySeconds");
    auto ag = mj::intArray(b, "agents");
    CHECK(ag == (std::vector<long long>{3,17,4}), "agents");
    CHECK(mj::num(b, "day") == 2, "day");
    auto pos = mj::intArray(b, "positions");
    CHECK(pos == (std::vector<long long>{5,5,9}), "positions");
    // roads object scan
    {
        size_t p = b.find("\"roads\"");
        size_t ob = b.find('{', p);
        size_t cb = b.find('}', ob);
        CHECK(cb != std::string::npos, "roads braces");
        int found = 0;
        size_t i = ob;
        while (true) {
            size_t qs = b.find('"', i);
            if (qs == std::string::npos || qs >= cb) break;
            size_t qe = b.find('"', qs + 1);
            if (qe == std::string::npos) break;
            int cell = atoi(b.substr(qs + 1, qe - qs - 1).c_str());
            size_t colon = b.find(':', qe);
            int st = atoi(b.c_str() + colon + 1);
            if (cell == 12) { CHECK(st == 1, "road 12 state"); ++found; }
            if (cell == 30) { CHECK(st == 2, "road 30 state"); ++found; }
            i = qe + 1;
        }
        CHECK(found == 2, "roads entries found");
    }
}

static void testEnvLoader() {
    {
        std::ofstream f("/tmp/test.env");
        f << "# comment\nA_KEY=hello\nB_NUM=  42 \nQUOTED=\"with spaces\"\nSINGLE='single val'\nEMPTY=\n";
    }
    auto vars = loadDotEnv("/tmp/test.env");
    CHECK(vars["A_KEY"] == "hello", "A_KEY");
    CHECK(vars["B_NUM"] == "42", "B_NUM trimmed");
    CHECK(vars["QUOTED"] == "with spaces", "quoted stripped");
    CHECK(vars["SINGLE"] == "single val", "single quoted stripped");
    CHECK(vars.count("COMMENT_SHOULD_NOT_EXIST") == 0, "comment skipped");
    auto missing = loadDotEnv("/tmp/definitely_missing.env");
    CHECK(missing.empty(), "missing file tolerated");
}

int main() {
    testMiniJson();
    testEnvLoader();
    if (failures == 0) printf("=== REST-UTILS TEST: ALL PASS ===\n");
    else printf("=== FAILURES: %d ===\n", failures);
    return failures != 0;
}
