/******************************************
Copyright (C) 2009-2020 Authors of CryptoMiniSat, see AUTHORS file

SPDX-License-Identifier: MIT
***********************************************/

#include "gtest/gtest.h"

#include <algorithm>
#include <cstdio>
#include <functional>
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

//In the order given, as LRAT, but there may be useless ones: the reader of the log can drop them
bool follows(const vector<Cl>& from, const Cl& cl)
{
    std::set<int> val;
    for (const int l: cl) val.insert(-l);
    for (const auto& c: from) {
        std::set<int> left;
        for (const int l: c) if (!val.count(-l)) left.insert(l);
        if (left.empty()) return true;
        if (left.size() == 1) val.insert(*left.begin());
        else if (std::none_of(left.begin(), left.end(), [&](const int l) { return val.count(l); })) return false;
    }
    return false;
}

struct Simplified { string log; std::set<std::set<int>> cls; bool ok = true; };

const string all_passes = "must-scc-vrepl, full-probe, sub-impl, sub-cls-with-bin, distill-cls-onlyrem,"
    "occ-backw-sub, occ-resolv-subs, occ-rem-with-orgates, must-scc-vrepl, occ-bve, distill-cls-onlyrem,"
    "occ-backw-sub-str, sub-str-cls-with-bin, clean-cls, distill-cls, distill-bins";

Simplified simplify(const vector<Cl>& cls, const int nvars, const bool reasons,
    const string& strategy = all_passes, const vector<int>& keep_vars = {1, 2, 3})
{
    Simplified ret;
    char* buf = nullptr;
    size_t size = 0;
    FILE* f = open_memstream(&buf, &size);
    {
        SATSolver s;
        if (reasons) s.set_xlrup_del_reasons(f);
        else s.set_xlrup(f);
        s.reserve_input_clause_ids(cls.size());
        s.set_renumber(true);
        s.new_vars(nvars);
        for (const auto& c: cls) {
            vector<Lit> lits;
            for (const int l: c) lits.push_back(Lit(std::abs(l)-1, l < 0));
            s.add_clause(lits);
        }
        vector<Lit> keep;
        for (const int v: keep_vars) keep.push_back(Lit(v-1, false));
        s.simplify(&keep, &strategy);
        ret.ok = s.okay();
        if (ret.ok) {
            vector<Lit> lits;
            bool is_xor, rhs;
            s.start_getting_constraints(false);
            while (s.get_next_constraint(lits, is_xor, rhs)) {
                std::set<int> c;
                for (const Lit l: lits) c.insert(l.sign() ? -(int)l.var()-1 : (int)l.var()+1);
                if (!is_xor) ret.cls.insert(c);
            }
            s.end_getting_constraints();
        }
    }
    fclose(f);
    ret.log.assign(buf, size);
    free(buf);
    return ret;
}

struct Checked { int reasons = 0, lemmas = 0, weakened = 0, resolvents = 0, redundant = 0, equivalences = 0; };

//Read from the end: what is left, the weakened clauses and the equivalences have to give back the input
void check(const vector<Cl>& cls, const Simplified& simp, Checked& out)
{
    struct Del { char kind; int id; vector<int> implied_by; };
    std::map<int, Cl> all;
    std::set<int> alive;
    vector<Del> dels;
    std::map<int, vector<int>> lemmas;
    for (const auto& c: cls) { const int id = all.size()+1; all[id] = c; alive.insert(id); }
    std::istringstream in(simp.log);
    string line;
    while (std::getline(in, line)) {
        std::istringstream s(line);
        string first, second;
        s >> first >> second;
        if (first == "x" || first == "o" || first == "i") continue;
        const bool lemma = first == "l";
        if (lemma) { first = second; s >> second; }
        const auto rest = [&]() { Cl c; int l; while (s >> l && l != 0) c.push_back(l); return c; };
        if (string("dwre").find(second) == string::npos) {
            Cl c;
            if (second != "0") { c = rest(); c.push_back(std::stoi(second)); }
            const int id = std::stoi(first);
            all[id] = c;
            if (lemma) lemmas[id] = rest();
            else alive.insert(id);
            continue;
        }
        const Cl id = rest();
        ASSERT_EQ(id.size(), 1U) << line;
        ASSERT_EQ(alive.erase(id[0]), 1U) << line;
        dels.push_back({second[0], id[0], rest()});
    }

    std::set<int> known;
    for (const int id: alive) if (simp.cls.count({all.at(id).begin(), all.at(id).end()})) known.insert(id);
    //those of the oracle, when something needs them
    std::function<void(int)> derive = [&](const int id) {
        if (known.count(id) || !lemmas.count(id)) return;
        vector<Cl> from;
        for (const int h: lemmas.at(id)) {
            derive(h);
            ASSERT_TRUE(known.count(h)) << "lemma " << id << " needs " << h;
            from.push_back(all.at(h));
        }
        ASSERT_TRUE(follows(from, all.at(id))) << "lemma " << id;
        known.insert(id);
        out.lemmas++;
    };
    for (auto d = dels.rbegin(); d != dels.rend(); ++d) {
        if (d->kind == 'r') { out.redundant++; continue; }
        if (d->kind == 'w') {
            out.weakened++;
            for (const int id: d->implied_by) ASSERT_TRUE(known.count(id)) << "clause " << d->id << " needs resolvent " << id;
            out.resolvents += d->implied_by.size();
        }
        else if (d->kind == 'e') out.equivalences++;
        else {
            const Cl& cl = all.at(d->id);
            const bool tautology = std::any_of(cl.begin(), cl.end(), [&](const int l) {
                return std::find(cl.begin(), cl.end(), -l) != cl.end(); });
            vector<Cl> from;
            for (const int id: d->implied_by) {
                derive(id);
                ASSERT_TRUE(known.count(id)) << "clause " << d->id << " needs " << id;
                from.push_back(all.at(id));
            }
            if (!from.empty()) out.reasons++;
            ASSERT_TRUE(tautology || follows(from, cl)) << "clause " << d->id << " has no reason";
        }
        known.insert(d->id);
    }
    for (int id = 1; id <= (int)cls.size(); id++) ASSERT_TRUE(known.count(id)) << "input clause " << id;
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

TEST(del_reasons, give_back_the_input)
{
    std::mt19937 rnd(1);
    Checked sum;
    for (int i = 0; i < 200; i++) {
        const int nvars = 15 + rnd() % 30;
        const auto cls = random_cnf(rnd, nvars);
        const auto simp = simplify(cls, nvars, true);
        if (!simp.ok) continue;
        check(cls, simp, sum);
        if (HasFatalFailure()) return;
    }
    EXPECT_GT(sum.reasons, 1000);
    EXPECT_GT(sum.weakened, 1000);
    EXPECT_GT(sum.resolvents, 1000);
    EXPECT_GT(sum.redundant, 100);
    EXPECT_GT(sum.equivalences, 10);
}

TEST(del_reasons, oracle)
{
    std::mt19937 rnd(1);
    Checked sum;
    for (int i = 0; i < 200; i++) {
        const int nvars = 30 + rnd() % 30;
        const auto cls = random_cnf(rnd, nvars);
        vector<int> keep;
        for (int v = 1; v <= nvars; v++) if (rnd() % 2) keep.push_back(v);
        const auto simp = simplify(cls, nvars, true, "must-scc-vrepl, occ-bve, must-renumber, oracle-vivif-sparsify-mustfinish,"
            "distill-cls, occ-bve, must-scc-vrepl, must-renumber, sub-impl, oracle-vivif-sparsify-mustfinish, clean-cls", keep);
        if (!simp.ok) continue;
        check(cls, simp, sum);
        if (HasFatalFailure()) return;
    }
    EXPECT_GT(sum.reasons, 1000);
}

TEST(del_reasons, oracle_lemmas)
{
    std::mt19937 rnd(1);
    Checked sum;
    for (int i = 0; i < 100; i++) {
        const int nvars = 50;
        vector<Cl> cls;
        while (cls.size() < nvars*4) {
            std::set<int> vars;
            while (vars.size() < 3) vars.insert(1 + rnd() % nvars);
            Cl c;
            for (const int v: vars) c.push_back(rnd() % 2 ? v : -v);
            cls.push_back(c);
        }
        const auto simp = simplify(cls, nvars, true, "must-renumber, oracle-sparsify, clean-cls");
        if (!simp.ok) continue;
        check(cls, simp, sum);
        if (HasFatalFailure()) return;
    }
    EXPECT_GT(sum.reasons, 100);
    EXPECT_GT(sum.lemmas, 100);
}

struct Derived { int units = 0, bins = 0, longs = 0, lemmas = 0; };

//Read from the front: each clause follows from the IDs it has
void check_front(const vector<Cl>& cls, const Simplified& simp, Derived& out)
{
    std::map<int, Cl> all;
    for (const auto& c: cls) all.emplace(all.size()+1, c);
    std::istringstream in(simp.log);
    string line;
    while (std::getline(in, line)) {
        std::istringstream s(line);
        string first, second;
        s >> first;
        if (first == "x" || first == "o" || first == "i") continue;
        const bool lemma = first == "l";
        if (lemma) s >> first;
        Cl c;
        vector<Cl> from;
        s >> second;
        if (string("dwre").find(second) != string::npos) continue;
        for (int l = std::stoi(second); l != 0; s >> l) c.push_back(l);
        for (int h; s >> h && h != 0;) {
            ASSERT_TRUE(all.count(h)) << line;
            from.push_back(all.at(h));
        }
        ASSERT_TRUE(follows(from, c)) << line;
        all[std::stoi(first)] = c;
        (lemma ? out.lemmas : c.size() == 1 ? out.units : c.size() == 2 ? out.bins : out.longs)++;
    }
}

vector<Cl> random_3cnf(std::mt19937& rnd, const int nvars, const double ratio, const bool satisfiable)
{
    vector<bool> sol(nvars+1);
    for (int v = 1; v <= nvars; v++) sol[v] = rnd() % 2;
    vector<Cl> cls;
    while (cls.size() < nvars*ratio) {
        std::set<int> vars;
        while (vars.size() < 3) vars.insert(1 + rnd() % nvars);
        Cl c;
        for (const int v: vars) c.push_back(rnd() % 2 ? v : -v);
        if (!satisfiable || std::any_of(c.begin(), c.end(), [&](const int l) { return sol[std::abs(l)] == (l > 0); })) cls.push_back(c);
    }
    return cls;
}

TEST(del_reasons, backbone)
{
    std::mt19937 rnd(1);
    Derived sum;
    for (int i = 0; i < 100; i++) {
        const int nvars = 60 + rnd() % 60;
        const auto cls = random_3cnf(rnd, nvars, 4.6, true);
        const auto simp = simplify(cls, nvars, true, "backbone");
        ASSERT_TRUE(simp.ok);
        check_front(cls, simp, sum);
        if (HasFatalFailure()) return;
    }
    EXPECT_GT(sum.lemmas, 1000);
    EXPECT_GT(sum.units, 500);
}

TEST(del_reasons, oracle_vivif)
{
    std::mt19937 rnd(1);
    Derived sum;
    Checked removed;
    int unsat = 0;
    for (int i = 0; i < 200; i++) {
        const int nvars = 30 + rnd() % 40;
        const auto cls = random_3cnf(rnd, nvars, 3 + rnd() % 20 / 10.0, i % 4);
        const auto simp = simplify(cls, nvars, true, "oracle-vivif, clean-cls");
        check_front(cls, simp, sum);
        if (HasFatalFailure()) return;
        unsat += !simp.ok;
        if (simp.ok) check(cls, simp, removed);
        if (HasFatalFailure()) return;
    }
    EXPECT_GT(sum.lemmas, 1000);
    EXPECT_GT(sum.bins, 500);
    EXPECT_GT(sum.units, 100);
    EXPECT_GT(unsat, 5);
    EXPECT_GT(removed.reasons, 1000);
}

//A redundant binary that subsumes an irredundant one has to become irredundant
TEST(del_reasons, redundant_bin_subsumes_irred_bin)
{
    const vector<Cl> cls = {{6, 10, 4}, {14, -7}, {-7, 10, 6}, {-33, -28, 30, -45}, {8, -10, 7}, {-44, -52, 47, 49, 45},
        {-46, -39, 40, -42, -41}, {-14, 7}, {-32, -36, -37, 39, -14}, {-51, -49, 54, -46}, {-47, -49, 44, 45, -42},
        {-4, 6, 7}, {-48, -45, 46, -44}, {-40, 46, 41}, {7, 6, -8, 14}, {35, 30, -32}};
    const vector<int> keep = {30, 27, 42, 10, 25, 17, 20, 9, 13, 6, 7, 15, 32, 23, 38, 4, 19, 24, 2, 43, 48, 31, 14, 51};
    Checked sum;
    check(cls, simplify(cls, 54, true, "must-scc-vrepl, occ-backw-sub, occ-ternary-res, occ-bve, sub-impl", keep), sum);
}

TEST(del_reasons, not_in_normal_xlrup)
{
    std::mt19937 rnd(1);
    const auto cls = random_cnf(rnd, 30);
    std::istringstream in(simplify(cls, 30, false).log);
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

namespace {

int count_models(const vector<Cl>& cls, const int nvars)
{
    int num = 0;
    for (int m = 0; m < 1 << nvars; m++)
        num += std::all_of(cls.begin(), cls.end(), [&](const Cl& c) {
            return std::any_of(c.begin(), c.end(), [&](const int l) { return ((m >> (std::abs(l)-1)) & 1) == (l > 0); }); });
    return num;
}

void check_or_gates(const vector<Cl>& cls, const int nvars)
{
    vector<int> all;
    for (int v = 1; v <= nvars; v++) all.push_back(v);
    const auto simp = simplify(cls, nvars, true, "occ-rem-with-orgates", all);
    if (!simp.ok) { EXPECT_EQ(count_models(cls, nvars), 0); return; }
    Checked out;
    check(cls, simp, out);
    vector<Cl> left;
    for (const auto& c: simp.cls) left.emplace_back(c.begin(), c.end());
    EXPECT_EQ(count_models(cls, nvars), count_models(left, nvars));
}

}

//The definition of one gate contains that of the other
TEST(del_reasons, or_gates_keep_the_count)
{
    check_or_gates({{1, 2, -3}, {3, -1}, {3, -2}, {1, 2, -3, -4}, {4, -1}, {4, -2}, {4, 3}}, 4);
}

TEST(del_reasons, random_or_gates_keep_the_count)
{
    std::mt19937 rnd(5);
    for (int t = 0; t < 3000 && !HasFailure(); t++) {
        const int nvars = 4 + rnd() % 5;
        auto lit = [&] { const int v = 1 + rnd() % nvars; return rnd() & 1 ? v : -v; };
        vector<Cl> cls;
        for (int i = 2 + rnd() % 4; i > 0; i--) {
            const int out = lit();
            const size_t size = 2 + rnd() % 2;
            std::set<int> in;
            while (in.size() < size) { const int l = lit(); if (std::abs(l) != std::abs(out) && !in.count(-l)) in.insert(l); }
            for (const int l: in) cls.push_back({out, -l});
            Cl def(in.begin(), in.end());
            def.push_back(-out);
            cls.push_back(def);
        }
        check_or_gates(cls, nvars);
    }
}

//Nothing is written after stop_xlrup(), not even when the solver is destroyed, and the solver still works
TEST(del_reasons, stop)
{
    std::mt19937 rnd(3);
    char* buf = nullptr;
    size_t size = 0;
    FILE* f = open_memstream(&buf, &size);
    const auto cls = random_cnf(rnd, 30);
    {
        SATSolver s;
        s.set_xlrup_del_reasons(f, true);
        s.new_vars(60);
        auto add = [&](const int shift) {
            for (const auto& c: cls) {
                vector<Lit> lits;
                for (const int l: c) lits.push_back(Lit(std::abs(l)-1+shift, l < 0));
                s.add_clause(lits);
            }
        };
        add(0);
        s.simplify(nullptr, &all_passes);
        s.stop_xlrup();
        fflush(f);
        const size_t before = size;
        EXPECT_GT(before, 0U);
        const bool was_ok = s.okay();
        add(30);
        s.simplify(nullptr, &all_passes);
        EXPECT_EQ(s.solve() == l_True, was_ok);
        fflush(f);
        EXPECT_EQ(size, before);
    }
    fclose(f);
    free(buf);
}

int main(int argc, char **argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
