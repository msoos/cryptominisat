/******************************************
Copyright (C) 2009-2020 Authors of CryptoMiniSat, see AUTHORS file

SPDX-License-Identifier: MIT
***********************************************/

#include "gtest/gtest.h"

#include <random>
#include <set>

#include "src/frat_check.h"
#include "src/oracle/oracle.h"

using std::vector;
using sspp::Lit;
using Cl = CMSat::FratCheck::Cl;

namespace {

Lit orc(const int l) { return l > 0 ? sspp::PosLit(l) : sspp::NegLit(-l); }
int dimacs(const Lit l) { return sspp::IsPos(l) ? sspp::VarOf(l) : -sspp::VarOf(l); }

struct Checked : public sspp::oracle::ProofSink {
    Checked(const int nvars, const vector<Cl>& cls) : oracle(nvars, {})
    {
        oracle.SetProof(this);
        for (const auto& c: cls) {
            EXPECT_EQ(checker.input(++id, c), "");
            vector<Lit> lits;
            for (const int l: c) lits.push_back(orc(l));
            oracle.AddClauseWithID(lits, id);
        }
    }
    int32_t learnt(const vector<Lit>& clause, const vector<int32_t>& chain) override
    {
        Cl c;
        for (const Lit l: clause) c.push_back(dimacs(l));
        EXPECT_EQ(checker.derived(++id, c, chain), "");
        num_learnt++;
        return id;
    }
    bool solve(const vector<int>& assumps)
    {
        vector<Lit> lits;
        Cl c;
        for (const int l: assumps) { lits.push_back(orc(l)); c.push_back(-l); }
        const auto ret = oracle.Solve(lits, false);
        EXPECT_FALSE(ret.isUnknown());
        if (ret.isFalse()) { EXPECT_EQ(checker.implied(c, oracle.GetChain()), ""); }
        return ret.isTrue();
    }

    CMSat::FratCheck checker;
    sspp::oracle::Oracle oracle;
    int32_t id = 0;
    int num_learnt = 0;
};

bool has_model(const int nvars, const vector<Cl>& cls, const vector<int>& assumps)
{
    for (uint32_t m = 0; m < (1U << nvars); m++) {
        const auto is_true = [&](const int l) { return ((m >> (std::abs(l)-1)) & 1) == (l > 0); };
        if (std::all_of(assumps.begin(), assumps.end(), is_true)
            && std::all_of(cls.begin(), cls.end(), [&](const Cl& c) { return std::any_of(c.begin(), c.end(), is_true); })) return true;
    }
    return false;
}

}

TEST(oracle_proof, clause_shortened_by_units)
{
    Checked c(4, {{1}, {-1, 2}, {-1, -2, 3, 4}, {-1, 3, -4}});
    EXPECT_FALSE(c.solve({-3, 2}));
}

TEST(oracle_proof, unsat_while_adding)
{
    Checked c(2, {{1}, {-1, 2}, {-1, -2}});
    EXPECT_FALSE(c.solve({}));
}

TEST(oracle_proof, random)
{
    std::mt19937 rnd(1);
    int sat = 0, unsat = 0, learnt = 0;
    for (int i = 0; i < 300; i++) {
        const int nvars = 10;
        vector<Cl> cls;
        while (cls.size() < 38) {
            std::set<int> vars;
            const size_t size = rnd() % 25 == 0 ? 1 : 3;
            while (vars.size() < size) vars.insert(1 + rnd() % nvars);
            Cl c;
            for (const int v: vars) c.push_back(rnd() % 2 ? v : -v);
            cls.push_back(c);
        }
        Checked c(nvars, cls);
        for (int k = 0; k < 10; k++) {
            std::set<int> vars;
            const size_t num = rnd() % 4;
            while (vars.size() < num) vars.insert(1 + rnd() % nvars);
            vector<int> assumps;
            for (const int v: vars) assumps.push_back(rnd() % 2 ? v : -v);
            const bool ret = c.solve(assumps);
            ASSERT_EQ(ret, has_model(nvars, cls, assumps));
            (ret ? sat : unsat)++;
        }
        learnt += c.num_learnt;
        if (HasFailure()) return;
    }
    EXPECT_GT(sat, 100);
    EXPECT_GT(unsat, 1000);
    EXPECT_GT(learnt, 300);
}

int main(int argc, char **argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
