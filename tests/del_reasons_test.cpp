/******************************************
Copyright (C) 2009-2020 Authors of CryptoMiniSat, see AUTHORS file

SPDX-License-Identifier: MIT
***********************************************/

#include "gtest/gtest.h"

#include <cstdio>
#include <map>
#include <random>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include "cryptominisat5/cryptominisat.h"

using namespace CMSat;
using std::string;
using std::vector;

namespace {

typedef vector<int> Cl;

bool follows(const vector<Cl>& from, const Cl& cl)
{
    std::set<int> val;
    for (const int l: cl) val.insert(-l);
    for (bool changed = true; changed;) {
        changed = false;
        for (const auto& c: from) {
            std::set<int> left;
            bool sat = false;
            for (const int l: c) {
                if (val.count(l)) sat = true;
                else if (!val.count(-l)) left.insert(l);
            }
            if (sat) continue;
            if (left.empty()) return true;
            if (left.size() == 1) { val.insert(*left.begin()); changed = true; }
        }
    }
    return false;
}

string simplify(const vector<Cl>& cls, const int nvars, const bool reasons)
{
    char* buf = nullptr;
    size_t size = 0;
    FILE* f = open_memstream(&buf, &size);
    {
        SATSolver s;
        if (reasons) s.set_xlrup_del_reasons(f);
        else s.set_xlrup(f);
        s.reserve_input_clause_ids(cls.size());
        s.new_vars(nvars);
        for (const auto& c: cls) {
            vector<Lit> lits;
            for (const int l: c) lits.push_back(Lit(std::abs(l)-1, l < 0));
            s.add_clause(lits);
        }
        const vector<Lit> keep = {Lit(0, false), Lit(1, false), Lit(2, false)};
        const string strategy = "must-scc-vrepl, full-probe, sub-impl, sub-cls-with-bin, distill-cls-onlyrem,"
            "occ-backw-sub, occ-resolv-subs, occ-rem-with-orgates, must-scc-vrepl, occ-bve, distill-cls-onlyrem,"
            "occ-backw-sub-str, sub-str-cls-with-bin, clean-cls, distill-cls, distill-bins";
        s.simplify(&keep, &strategy);
    }
    fclose(f);
    const string ret(buf, size);
    free(buf);
    return ret;
}

struct Checked { int reasons = 0, input_unexplained = 0, weakened = 0; };

void check(const vector<Cl>& cls, const string& log, Checked& out)
{
    std::map<int, Cl> alive;
    for (const auto& c: cls) { const int id = alive.size()+1; alive[id] = c; }
    std::istringstream in(log);
    string line;
    while (std::getline(in, line)) {
        std::istringstream s(line);
        string first, second;
        s >> first >> second;
        if (first == "x" || first == "o" || first == "i") continue;
        const auto rest = [&]() { Cl c; int l; while (s >> l && l != 0) c.push_back(l); return c; };
        if (second != "d" && second != "w") {
            Cl c;
            if (second != "0") { c = rest(); c.push_back(std::stoi(second)); }
            alive[std::stoi(first)] = c;
            continue;
        }
        const Cl gone = rest();
        const Cl ids = rest();
        ASSERT_EQ(gone.size(), 1U) << line;
        const Cl cl = alive.at(gone[0]);
        alive.erase(gone[0]);
        if (second == "w") { out.weakened++; continue; }
        vector<Cl> from;
        if (!ids.empty()) {
            for (const int id: ids) {
                ASSERT_TRUE(alive.count(id)) << "reason " << id << " is gone: " << line;
                from.push_back(alive.at(id));
            }
            out.reasons++;
            ASSERT_TRUE(follows(from, cl)) << line;
        } else if (gone[0] <= (int)cls.size()) {
            for (const auto& a: alive) from.push_back(a.second);
            if (!follows(from, cl)) out.input_unexplained++;
        }
    }
}

vector<Cl> random_cnf(std::mt19937& rnd, const int nvars)
{
    vector<Cl> cls;
    for (int i = 0; i < nvars*5/2; i++) {
        std::set<int> vars;
        const int from = rnd() % (nvars-8);
        const size_t size = 2 + rnd() % 3;
        while (vars.size() < size) vars.insert(1 + from + rnd() % 9);
        Cl c;
        for (const int v: vars) c.push_back(rnd() % 2 ? v : -v);
        cls.push_back(c);
        if (rnd() % 4 == 0) {
            const int v = 1 + rnd() % nvars;
            if (!vars.count(v)) { c.push_back(v); cls.push_back(c); }
        }
    }
    return cls;
}

}

TEST(del_reasons, imply_the_removed_clause)
{
    std::mt19937 rnd(1);
    Checked sum;
    for (int i = 0; i < 200; i++) {
        const int nvars = 15 + rnd() % 30;
        const auto cls = random_cnf(rnd, nvars);
        check(cls, simplify(cls, nvars, true), sum);
        if (HasFatalFailure()) return;
    }
    EXPECT_GT(sum.reasons, 1000);
    EXPECT_GT(sum.weakened, 1000);
    EXPECT_EQ(sum.input_unexplained, 0);
}

TEST(del_reasons, not_in_normal_xlrup)
{
    std::mt19937 rnd(1);
    const auto cls = random_cnf(rnd, 30);
    std::istringstream in(simplify(cls, 30, false));
    string line;
    int dels = 0;
    while (std::getline(in, line)) {
        std::istringstream s(line);
        string first, second, id, end, more;
        s >> first >> second >> id >> end;
        EXPECT_NE(second, "w");
        if (second != "d") continue;
        dels++;
        EXPECT_EQ(end, "0");
        EXPECT_FALSE(s >> more) << line;
    }
    EXPECT_GT(dels, 0);
}

int main(int argc, char **argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
