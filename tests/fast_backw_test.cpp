/******************************************
Copyright (C) 2009-2020 Authors of CryptoMiniSat, see AUTHORS file

SPDX-License-Identifier: MIT
***********************************************/

#include "gtest/gtest.h"

#include <cstdlib>
#include <map>
#include <random>
#include <set>
#include <vector>

#include "cryptominisat5/cryptominisat.h"

using namespace CMSat;
using std::vector;

namespace {

typedef vector<vector<Lit>> Cnf;

Cnf random_cnf(std::mt19937& rnd, const uint32_t nvars)
{
    Cnf cnf;
    for (int i = nvars * (1 + rnd() % 3); i > 0; i--) {
        std::set<uint32_t> vars;
        const size_t size = 2 + rnd() % 2;
        while (vars.size() < size) vars.insert(rnd() % nvars);
        vector<Lit> cl;
        for (const auto v: vars) cl.push_back(Lit(v, rnd() & 1));
        cnf.push_back(cl);
    }
    return cnf;
}

vector<uint32_t> models_of(const Cnf& cnf, const uint32_t nvars)
{
    vector<uint32_t> models;
    for (uint32_t m = 0; m < 1U << nvars; m++) {
        bool ok = true;
        for (const auto& cl: cnf) {
            bool sat = false;
            for (const Lit l: cl) sat |= ((m >> l.var()) & 1) != l.sign();
            ok &= sat;
        }
        if (ok) models.push_back(m);
    }
    return models;
}

//From the last variable to the first: it is dropped if those that are still there define it
std::set<uint32_t> dropped_brute_force(const vector<uint32_t>& models, const uint32_t nvars)
{
    std::set<uint32_t> dropped;
    uint32_t left = (1U << nvars) - 1;
    for (uint32_t v = nvars; v-- > 0;) {
        const uint32_t others = left & ~(1U << v);
        std::map<uint32_t, uint32_t> value;
        bool defined = true;
        for (const auto m: models) defined &= value.emplace(m & others, (m >> v) & 1).first->second == ((m >> v) & 1);
        if (defined) { dropped.insert(v); left = others; }
    }
    return dropped;
}

//As Arjun does: two copies, and an indicator for each variable that makes its copies equal
std::set<uint32_t> dropped_fast_backw(const Cnf& cnf, const uint32_t nvars)
{
    SATSolver s;
    s.set_up_for_arjun();
    s.set_bve(0);
    s.new_vars(3 * nvars);
    vector<uint32_t> indic_to_var(3 * nvars, var_Undef);
    for (const auto& cl: cnf) for (const uint32_t shift: {0U, nvars}) {
        vector<Lit> c;
        for (const Lit l: cl) c.push_back(Lit(l.var() + shift, l.sign()));
        s.add_clause(c);
    }
    for (uint32_t v = 0; v < nvars; v++) {
        indic_to_var[2 * nvars + v] = v;
        s.add_clause({Lit(v, false), Lit(v + nvars, true), Lit(2 * nvars + v, true)});
        s.add_clause({Lit(v, true), Lit(v + nvars, false), Lit(2 * nvars + v, true)});
    }

    vector<Lit> assumptions;
    for (uint32_t v = 0; v + 1 < nvars; v++) assumptions.push_back(Lit(2 * nvars + v, false));
    uint32_t test_var = nvars - 1;
    uint32_t test_indic = 2 * nvars + test_var;
    assumptions.push_back(Lit(test_var, false));
    assumptions.push_back(Lit(test_var + nvars, true));

    vector<uint32_t> non_indep, indep;
    FastBackwData b;
    b._assumptions = &assumptions;
    b.indic_to_var = &indic_to_var;
    b.orig_num_vars = nvars;
    b.non_indep_vars = &non_indep;
    b.indep_vars = &indep;
    b.fast_backw_on = true;
    b.test_var = &test_var;
    b.test_indic = &test_indic;
    b.max_confl = 20000;
    EXPECT_NE(s.find_fast_backw(b), l_False);
    EXPECT_EQ(test_var, var_Undef);
    EXPECT_EQ(non_indep.size() + indep.size(), nvars);
    return {non_indep.begin(), non_indep.end()};
}

}

TEST(fast_backw, same_as_brute_force)
{
    std::mt19937 rnd(1);
    int num = 0;
    size_t dropped = 0;
    while (num < 1000 && !HasFailure()) {
        const uint32_t nvars = 3 + rnd() % 8;
        const auto cnf = random_cnf(rnd, nvars);
        const auto models = models_of(cnf, nvars);
        if (models.empty()) continue;
        num++;
        const auto want = dropped_brute_force(models, nvars);
        dropped += want.size();
        EXPECT_EQ(dropped_fast_backw(cnf, nvars), want);
    }
    EXPECT_GT(dropped, 0U);
}

int main(int argc, char **argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
